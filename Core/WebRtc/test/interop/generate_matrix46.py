#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Ativos da matriz de modos (4.6), em Core/WebRtc/test/data/media/:
#   - video marcado (numero do quadro em 12 barras, quadros claros em 15, 30 e 45) a 10 quadros/s
#     em VP8, VP9, AV1, H.265 e H.264 Main e High (sem quadros B);
#   - H.264 Baseline 640x360 a 30 quadros/s (a direcao servidor -> Chrome com resolucao e taxa
#     diferentes das da camera do Chrome, 320x180 a 15);
#   - audio com bipes em 1, 2 e 3 s: Opus estereo (bipe 1 so no canal esquerdo, 2 so no direito,
#     3 nos dois), PCMU e PCMA (8 kHz, pacotes de 20 ms); e o WAV estereo da camera falsa.
#  Os pacotes de audio vao no formato da 4.5: tamanho de 4 bytes (little-endian) + carga.

import argparse
import math
import struct
import subprocess
import wave
from pathlib import Path

from generate_video43 import FRAMES
from generate_audio45 import ogg_packets

HERE = Path(__file__).resolve().parent
DESTINATION = HERE.parent / "data" / "media"
MATRIX_FPS = 10

H264 = ["-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-pix_fmt", "yuv420p", "-bf", "0"]
# Main e High precisam de um preset que use CABAC (e 8x8): no ultrafast o x264 rotula o fluxo
# como Constrained Baseline, qualquer que seja o -profile pedido.
H264V = ["-c:v", "libx264", "-preset", "veryfast", "-tune", "zerolatency", "-pix_fmt", "yuv420p", "-bf", "0"]
X264P = "aud=1:repeat-headers=1:keyint=10:min-keyint=10:scenecut=0"
CODECS = {
    "marked_vp8.ivf": (["-c:v", "libvpx", "-deadline", "realtime", "-cpu-used", "8", "-g", "10", "-b:v", "500k", "-f", "ivf"], 320, 180, MATRIX_FPS),
    "marked_vp9.ivf": (["-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-g", "10", "-b:v", "500k", "-f", "ivf"], 320, 180, MATRIX_FPS),
    "marked_av1.ivf": (["-c:v", "libaom-av1", "-cpu-used", "8", "-row-mt", "1", "-g", "10", "-b:v", "500k", "-f", "ivf"], 320, 180, MATRIX_FPS),
    "marked_h265.265": (["-c:v", "libx265", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                          "-x265-params", "aud=1:repeat-headers=1:keyint=10:min-keyint=10:scenecut=0:bframes=0:log-level=error", "-f", "hevc"], 320, 180, MATRIX_FPS),
    "marked_h264_main.264": (H264V + ["-profile:v", "main", "-x264-params", X264P + ":cabac=1", "-f", "h264"], 320, 180, MATRIX_FPS),
    "marked_h264_high.264": (H264V + ["-profile:v", "high", "-x264-params", X264P + ":cabac=1:8x8dct=1", "-f", "h264"], 320, 180, MATRIX_FPS),
    "marked_h264_640.264": (H264 + ["-profile:v", "baseline", "-x264-params", "aud=1:repeat-headers=1:keyint=30:min-keyint=30:scenecut=0", "-f", "h264"], 640, 360, 30),
}


def rgb(number, width, height):
    """O quadro marcado da 4.3, na escala de 'largura' (as barras e a leitura escalam juntas)."""
    k = width // 320
    background = 240 if number in (15, 30, 45) else 32
    frame = bytearray([background, background, background] * (width * height))
    for bit in range(12):
        color = b"\xff\xff\xff" if number & (1 << bit) else b"\x00\x00\x00"
        x0 = (16 + bit * 24) * k
        for y in range(35 * k, 145 * k):
            line = (y * width + x0) * 3
            frame[line:line + 18 * k * 3] = color * (18 * k)
    return frame


def video(name, encoder, width, height, fps, frames_list):
    output = DESTINATION / name
    command_line = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pixel_format", "rgb24",
               "-video_size", f"{width}x{height}", "-framerate", str(fps), "-i", "pipe:0", "-an", *encoder, str(output)]
    with subprocess.Popen(command_line, stdin=subprocess.PIPE, stderr=subprocess.PIPE) as ff:
        for number in range(frames_list):
            ff.stdin.write(rgb(number, width, height))
        ff.stdin.close()
        err = ff.stderr.read()
        if ff.wait() != 0:
            raise RuntimeError(f"{name}: {err.decode('utf-8', 'replace')[-1000:]}")
    print(name, output.stat().st_size)


def beeps_list(hz, channels, seconds=4, start_s=0.0):
    """PCM s16 com bipes de 100 ms a 1 kHz em 1, 2 e 3 s (+inicio_s); estereo: 1 no L, 2 no R, 3 nos dois."""
    pcm = bytearray()
    for i in range(int(hz * seconds)):
        t = i / hz - start_s
        tom = int(15000 * math.sin(2 * math.pi * 1000 * t))
        sides = []
        for c in range(channels):
            link = False
            for k, x in enumerate((1, 2, 3)):
                if 0 <= t - x < 0.1:
                    link = channels == 1 or k == 2 or k == c
            sides.append(tom if link else 0)
        pcm.extend(struct.pack("<" + "h" * channels, *sides))
    return bytes(pcm)


def write_packets(name, packets):
    with (DESTINATION / name).open("wb") as f:
        for p in packets:
            f.write(struct.pack("<I", len(p)))
            f.write(p)
    print(name, len(packets), "packets")


def audio():
    # Opus estereo, 20 ms
    pcm = beeps_list(48000, 2)
    ogg = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "s16le", "-ar", "48000", "-ac", "2", "-i", "pipe:0",
                          "-c:a", "libopus", "-application", "lowdelay", "-frame_duration", "20", "-b:a", "96k", "-f", "ogg", "pipe:1"],
                         input=pcm, capture_output=True, check=True).stdout
    write_packets("beeps_opus_stereo.bin", list(ogg_packets(ogg))[2:][:200])
    # G.711 a 8 kHz: 160 amostras (bytes) por pacote
    pcm8 = beeps_list(8000, 1)
    for name, codec in (("beeps_pcmu.bin", "pcm_mulaw"), ("beeps_pcma.bin", "pcm_alaw")):
        raw = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "s16le", "-ar", "8000", "-ac", "1", "-i", "pipe:0",
                                "-c:a", codec, "-f", codec.split("_")[1], "pipe:1"], input=pcm8, capture_output=True, check=True).stdout
        write_packets(name, [raw[i:i + 160] for i in range(0, len(raw) - 159, 160)])
    # camera falsa estereo: como o camera45.wav (10 ms de folga no comeco), no ciclo do video
    with wave.open(str(DESTINATION / "camera46_stereo.wav"), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(48000)
        w.writeframes(beeps_list(48000, 2, seconds=10, start_s=0.01))   # 10 s: o ciclo do Y4M (150 quadros a 15)
    print("camera46_stereo.wav")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", choices=("video", "audio"))
    args = ap.parse_args()
    DESTINATION.mkdir(parents=True, exist_ok=True)
    if args.only != "audio":
        for name, (encoder, width, height, fps) in CODECS.items():
            video(name, encoder, width, height, fps, FRAMES if fps != 30 else 90)
    if args.only != "video":
        audio()


if __name__ == "__main__":
    main()
