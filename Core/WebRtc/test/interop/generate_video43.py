"""Gera quadros com numero binario visivel e codifica H.264 Annex-B para 4.3.

Com --fps 30 --frames 120 (8.1): a mesma volta de 4 s a 30 qps, quadros claros em 1, 2 e 3 s (junto
dos bipes do gera_audio45). A 15 qps um quadro dura 66,7 ms, mais que o limite de +-40 ms da sincronia
A/V; a 30 qps, 33,3 ms."""

import argparse
import subprocess
from pathlib import Path

WIDTH, HEIGHT, FRAMES, FPS = 320, 180, 60, 15


def rgb(number, fps=FPS):
    background = 240 if number in (fps, 2 * fps, 3 * fps) else 32
    frame = bytearray([background, background, background] * (WIDTH * HEIGHT))
    for bit in range(12):
        bright = bool(number & (1 << bit))
        color = b"\xff\xff\xff" if bright else b"\x00\x00\x00"
        x0 = 16 + bit * 24
        for y in range(35, 145):
            for x in range(x0, x0 + 18):
                i = (y * WIDTH + x) * 3
                frame[i:i + 3] = color
    return frame


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("output", type=Path)
    ap.add_argument("--fps", type=int, default=FPS)
    ap.add_argument("--frames", dest="frames_list", type=int, default=FRAMES)
    args = ap.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    command_line = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
               "-f", "rawvideo", "-pixel_format", "rgb24", "-video_size",
               f"{WIDTH}x{HEIGHT}", "-framerate", str(args.fps), "-i", "pipe:0",
               "-an", "-c:v", "libx264", "-preset", "ultrafast", "-tune",
               "zerolatency", "-profile:v", "baseline", "-pix_fmt", "yuv420p",
               "-x264-params", f"aud=1:repeat-headers=1:keyint={args.fps}:min-keyint={args.fps}:scenecut=0",
               "-f", "h264", str(args.output)]
    with subprocess.Popen(command_line, stdin=subprocess.PIPE) as ff:
        for number in range(args.frames_list):
            ff.stdin.write(rgb(number, args.fps))
        ff.stdin.close()
        if ff.wait() != 0:
            raise RuntimeError("FFmpeg failed")


if __name__ == "__main__":
    main()
