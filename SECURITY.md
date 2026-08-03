# Security notes — X-USB Simulator

## Threat model

The driver DLL runs **inside the DAW process** (that is how ASIO works), so any
crash or memory corruption in it takes the DAW down — and any code execution
bug would execute inside the DAW. The two untrusted input surfaces are:

1. **The shared-memory control block** (`Local\XUSBSimShm`) — writable by any
   process running in the same user session.
2. **Media files** (WAV/FLAC/MP3, manifests, session JSON) — whatever the user
   points the simulator at, including files received from other people.

## Hardening applied (audit of 2026-08-01)

| # | Finding | Fix |
|---|---------|-----|
| 1 | NaN/Infinity in shm `seekSeconds`/`loopA`/`loopB` reached float→int casts (undefined behavior in-process) | `isfinite` + range clamps in `Session::seekSeconds` / `Session::setLoop` |
| 2 | Crafted files claiming absurd formats (e.g. 4 GHz sample rate, hundreds of channels) drove huge allocations — denial of service inside the DAW | decoder properties validated: rate 8 kHz–384 kHz, ≤32 channels; offending file rejected with a visible load error |
| 3 | Manifest files were read whole with no size limit | 1 MB cap |
| 4 | NaN samples in a crafted float WAV passed the `[-1,1]` clamp (NaN comparisons are false) into an undefined float→int cast | explicit `isfinite` check in the sample-conversion and peak-meter loops |
| 5 | Race: host `setSampleRate()` could run concurrently with control-thread session commands (load/play/seek) over the same `Session` | `sessionOpMu_` mutex serializes all session operations |
| 6 | Folder scan opened a decoder (incl. full MP3 length scans) for *every* file in arbitrarily large folders even after all 32 channels were assigned | channel-capacity check moved before decoder open; sequential scans stop at 32 |
| 7 | Registering the DLL from a user-writable folder lets any same-user code replace the DLL that DAWs then load | installer places the DLL in `Program Files` (admin-only write) and registers it there; portable mode documents the tradeoff |
| 8 | Session JSON (`_xusbsim_session.json`) inside a received session folder is untrusted | control app parses defensively: type/range-checked values, file list filtered against the actual directory listing |
| 9 | Manifest line `chan` values were unvalidated | must be `1..32`, `+`, or `*`; anything else is ignored |

Command/status fields consumed from shared memory are bounds-checked (fixed-size
buffers with forced NUL termination, unknown command ids ignored, channel
indices validated in `createBuffers`/`getChannelInfo`).

## Accepted risks (by design)

- **Same-user IPC**: any process in the user's session can command the driver
  (load/play a file of its choosing). This equals the privilege such a process
  already has; the block carries no secrets and commands cannot escape the
  parsing constraints above. Restricting the DACL further would break the
  control app with no real gain against same-user malware.
- **Third-party decoders** (`dr_wav`/`dr_flac`/`dr_mp3`, public domain,
  vendored from upstream master): mature and widely fuzzed, but they parse
  untrusted files in-process. Keep them updated when rebuilding.
- **Unsigned binaries**: the DLL/EXE/installer are not code-signed, so
  SmartScreen/AV may warn on first run. Signing requires a certificate the
  project does not have.

## Reporting

This is a local practice tool with no network I/O of any kind (nothing listens,
nothing phones home). If you find an issue, open one in the project tracker.
