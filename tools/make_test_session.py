"""Generate a deterministic 32-channel test session.

Creates:
  <out>/               32 mono 16-bit WAVs, channel N = sine at 110*N Hz, -9 dBFS
  <out>_interleaved.wav  the same content as one 32-channel WAV

Usage: python make_test_session.py [--out test_session] [--rate 48000] [--seconds 15]
"""
import argparse
import array
import math
import os
import wave

AMP = 0.35  # ~ -9 dBFS


def channel_samples(ch: int, rate: int, n: int):
    freq = 110.0 * ch
    w = 2.0 * math.pi * freq / rate
    scale = AMP * 32767.0
    sin = math.sin
    return array.array("h", (int(scale * sin(w * i)) for i in range(n)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="test_session")
    ap.add_argument("--rate", type=int, default=48000)
    ap.add_argument("--seconds", type=float, default=15.0)
    args = ap.parse_args()

    n = int(args.rate * args.seconds)
    os.makedirs(args.out, exist_ok=True)

    channels = []
    for ch in range(1, 33):
        data = channel_samples(ch, args.rate, n)
        channels.append(data)
        path = os.path.join(args.out, f"{ch:02d}_tone{110 * ch}Hz.wav")
        with wave.open(path, "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(args.rate)
            w.writeframes(data.tobytes())
        print(f"wrote {path}")

    inter = array.array("h", bytes(2 * n * 32))
    for c, data in enumerate(channels):
        inter[c::32] = data
    ipath = args.out.rstrip("\\/") + "_interleaved.wav"
    with wave.open(ipath, "wb") as w:
        w.setnchannels(32)
        w.setsampwidth(2)
        w.setframerate(args.rate)
        w.writeframes(inter.tobytes())
    print(f"wrote {ipath}")


if __name__ == "__main__":
    main()
