"""Gera Y4M de camera falsa com numero de quadro para Chrome 4.4."""

import argparse
import subprocess
from pathlib import Path
from generate_video43 import WIDTH, HEIGHT, FPS, rgb


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    command = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo",
               "-pixel_format", "rgb24", "-video_size", f"{WIDTH}x{HEIGHT}",
               "-framerate", str(FPS), "-i", "pipe:0", "-pix_fmt", "yuv420p",
               "-f", "yuv4mpegpipe", str(args.output)]
    with subprocess.Popen(command, stdin=subprocess.PIPE) as ff:
        for number in range(150):
            ff.stdin.write(rgb(number))
        ff.stdin.close()
        if ff.wait() != 0:
            raise RuntimeError("FFmpeg failed")


if __name__ == "__main__":
    main()
