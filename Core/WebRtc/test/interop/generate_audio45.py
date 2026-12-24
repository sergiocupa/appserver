"""Gera packets Opus de 20 ms, com bipes em 1, 2 e 3 s."""

import argparse
import math
import struct
import subprocess
import wave
from pathlib import Path

HZ = 48000
SECONDS = 4


def ogg_packets(data):
    pos = 0
    pending = bytearray()
    while pos + 27 <= len(data):
        if data[pos:pos + 4] != b"OggS":
            raise ValueError("invalid Ogg page")
        nseg = data[pos + 26]
        table = data[pos + 27:pos + 27 + nseg]
        body = pos + 27 + nseg
        for width in table:
            pending.extend(data[body:body + width])
            body += width
            if width < 255:
                yield bytes(pending)
                pending.clear()
        pos = body


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    pcm = bytearray()
    for i in range(HZ * SECONDS):
        t = i / HZ
        pulse = any(0 <= t - x < 0.1 for x in (1, 2, 3))
        value = int(15000 * math.sin(2 * math.pi * 1000 * t)) if pulse else 0
        pcm.extend(struct.pack("<h", value))
    cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "s16le",
           "-ar", str(HZ), "-ac", "1", "-i", "pipe:0", "-c:a", "libopus",
           "-application", "lowdelay", "-frame_duration", "20", "-b:a", "48k",
           "-f", "ogg", "pipe:1"]
    ogg = subprocess.run(cmd, input=pcm, capture_output=True, check=True).stdout
    frames = list(ogg_packets(ogg))[2:]
    if len(frames) < 200:
        raise RuntimeError(f"somente {len(frames)} packets")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(args.output.with_suffix(".wav")), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(HZ)
        w.writeframes(pcm)
    with wave.open(str(args.output.with_name("camera45.wav")), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(HZ)
        w.writeframes(bytes(HZ * 2 // 100) + pcm + bytes((6 * HZ - HZ // 100) * 2))
    with args.output.open("wb") as f:
        for p in frames[:200]:
            f.write(struct.pack("<I", len(p)))
            f.write(p)
    print(len(frames[:200]), "Opus packets")


if __name__ == "__main__":
    main()
