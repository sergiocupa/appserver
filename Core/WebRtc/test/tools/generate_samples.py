#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Amostras de video para os testes dos formatos de carga (etapa 2.8), geradas pelo FFmpeg:
#  1 s de testsrc2 320x240 a 30 quadros/s, quadro-chave a cada 15, sem quadros invisiveis
#  (sem alt-ref/lag) e sem quadros B, para que cada quadro do arquivo seja um quadro RTP.
#
#    h264.264  Annex-B, perfil baseline, 2 fatias por quadro, AUD no comeco de cada quadro
#    h265.265  Annex-B, AUD no comeco de cada quadro
#    vp8.ivf   vp9.ivf   av1.ivf  (IVF: um quadro por registro; AV1 em unidades temporais)
#
#  Grava em Core/WebRtc/test/data/media/ e confere que cada arquivo decodifica inteiro.
#  O FFmpeg vem de WRTC_FFMPEG (pasta ou executavel) ou do PATH.
#
#  uso: python generate_samples.py

import os, subprocess, sys
import ffmpeg_media

HERE = os.path.dirname(os.path.abspath(__file__))
DESTINATION = os.path.abspath(os.path.join(HERE, "..", "data", "media"))

INPUT = ["-f", "lavfi", "-i", "testsrc2=size=320x240:rate=30", "-frames:v", "30", "-pix_fmt", "yuv420p", "-threads", "2"]
NO_DELAY = ["-g", "15", "-deadline", "realtime", "-cpu-used", "8", "-auto-alt-ref", "0", "-lag-in-frames", "0", "-b:v", "500k"]

SAMPLES = [
    ("h264.264", ["-c:v", "libx264", "-profile:v", "baseline",
                  "-x264-params", "keyint=15:min-keyint=15:scenecut=0:slices=2:log-level=error",
                  "-bsf:v", "h264_metadata=aud=insert", "-f", "h264"]),
    ("h265.265", ["-c:v", "libx265",
                  "-x265-params", "keyint=15:min-keyint=15:scenecut=0:bframes=0:log-level=error",
                  "-bsf:v", "hevc_metadata=aud=insert", "-f", "hevc"]),
    ("vp8.ivf", ["-c:v", "libvpx", *NO_DELAY, "-f", "ivf"]),
    ("vp9.ivf", ["-c:v", "libvpx-vp9", *NO_DELAY, "-row-mt", "0", "-f", "ivf"]),
    ("av1.ivf", ["-c:v", "libaom-av1", "-usage", "realtime", "-cpu-used", "8", "-g", "15", "-lag-in-frames", "0",
                 "-b:v", "500k", "-f", "ivf"]),
]


def main():
    ffmpeg, _ = ffmpeg_media.find()
    if not ffmpeg:
        print("generate_samples: ffmpeg not found (WRTC_FFMPEG or PATH)"); return 1
    os.makedirs(DESTINATION, exist_ok=True)
    rc = 0
    for name, args in SAMPLES:
        output = os.path.join(DESTINATION, name)
        p = subprocess.run([ffmpeg, "-v", "error", "-y", *INPUT, *args, output], capture_output=True, text=True)
        if p.returncode != 0:
            print("%-9s FAILED: %s" % (name, p.stderr.strip())); rc = 1; continue
        c = ffmpeg_media.check(output)
        ok = c["frames"] == 30 and not c["errors"]
        print("%-9s %7d bytes  %-5s %sx%s  %d frames%s" % (name, os.path.getsize(output), c["codec"], c["width"], c["height"],
                                                          c["frames"], "" if ok else "  ERRO: " + (c["errors"] or "frames")))
        rc |= 0 if ok else 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
