"""Verify a capture made by asio_host_test against the generated test session.

Each captured channel N must contain (after trimming lead-in silence) a sine
at 110*N Hz at ~-9 dBFS. Frequency is estimated from zero crossings, level
from RMS.

Usage: python verify_capture.py [capture_dir] [--channels 32] [--min-signal 2.0]
"""
import argparse
import math
import os
import struct
import sys
import wave


def read_wav_mono(path):
    with wave.open(path, "rb") as w:
        assert w.getnchannels() == 1
        rate = w.getframerate()
        sw = w.getsampwidth()
        raw = w.readframes(w.getnframes())
    if sw == 4:
        vals = struct.unpack(f"<{len(raw) // 4}i", raw)
        return rate, [v / 2147483648.0 for v in vals]
    if sw == 2:
        vals = struct.unpack(f"<{len(raw) // 2}h", raw)
        return rate, [v / 32768.0 for v in vals]
    raise ValueError(f"unsupported sample width {sw}")


def analyze(samples, rate):
    thresh = 0.01
    start = next((i for i, v in enumerate(samples) if abs(v) > thresh), None)
    if start is None:
        return None
    end = len(samples) - next(
        (i for i, v in enumerate(reversed(samples)) if abs(v) > thresh), 0)
    seg = samples[start:end]
    if len(seg) < rate // 2:
        return None
    crossings = sum(
        1 for a, b in zip(seg, seg[1:]) if (a < 0.0) != (b < 0.0))
    freq = crossings * rate / (2.0 * len(seg))
    rms = math.sqrt(sum(v * v for v in seg) / len(seg))
    return freq, rms, len(seg) / rate


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("capture_dir", nargs="?", default="capture")
    ap.add_argument("--channels", type=int, default=32)
    ap.add_argument("--min-signal", type=float, default=2.0,
                    help="seconds of signal required per channel")
    args = ap.parse_args()

    expected_rms = 0.35 / math.sqrt(2.0)
    failures = 0
    for ch in range(1, args.channels + 1):
        path = os.path.join(args.capture_dir, f"cap_{ch:02d}.wav")
        if not os.path.exists(path):
            print(f"ch {ch:02d}: MISSING {path}")
            failures += 1
            continue
        rate, samples = read_wav_mono(path)
        res = analyze(samples, rate)
        if res is None:
            print(f"ch {ch:02d}: FAIL  no signal")
            failures += 1
            continue
        freq, rms, dur = res
        want = 110.0 * ch
        f_ok = abs(freq - want) / want < 0.02
        r_ok = abs(rms - expected_rms) / expected_rms < 0.08
        d_ok = dur >= args.min_signal
        ok = f_ok and r_ok and d_ok
        status = "ok  " if ok else "FAIL"
        print(f"ch {ch:02d}: {status} freq {freq:7.1f} Hz (want {want:7.1f})  "
              f"rms {rms:.4f} (want {expected_rms:.4f})  signal {dur:.2f} s")
        if not ok:
            failures += 1
    print("PASS" if failures == 0 else f"FAIL ({failures} channel(s))")
    sys.exit(0 if failures == 0 else 1)


if __name__ == "__main__":
    main()
