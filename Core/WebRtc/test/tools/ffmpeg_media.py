#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  FFmpeg para as ferramentas de midia dos testes do WebRtc (etapa 2.8): acha o ffmpeg/ffprobe
#  (variavel WRTC_FFMPEG = pasta ou executavel, ou o PATH) e confere se um arquivo decodifica.

import json, os, shutil, subprocess

EXT = ".exe" if os.name == "nt" else ""


def find():
    """(ffmpeg, ffprobe), ou (None, None) se nao houver."""
    folders = []
    v = os.environ.get("WRTC_FFMPEG")
    if v:
        folders.append(v if os.path.isdir(v) else os.path.dirname(v))
    w = shutil.which("ffmpeg")
    if w:
        folders.append(os.path.dirname(w))
    for p in folders:
        a, b = os.path.join(p, "ffmpeg" + EXT), os.path.join(p, "ffprobe" + EXT)
        if os.path.exists(a) and os.path.exists(b):
            return a, b
    return None, None


def check(file_path, fmt_name=None):
    """Decodifica o arquivo inteiro. Devolve {codec, largura, altura, quadros, erros}."""
    ffmpeg, ffprobe = find()
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found (WRTC_FFMPEG or PATH)")
    f = ["-f", fmt_name] if fmt_name else []
    p = subprocess.run([ffprobe, "-v", "error", "-count_frames", "-select_streams", "v:0", *f, "-i", file_path,
                        "-show_entries", "stream=codec_name,width,height,nb_read_frames", "-of", "json"],
                       capture_output=True, text=True)
    s = (json.loads(p.stdout or "{}").get("streams") or [{}])[0]
    # relogio do arquivo sem conversao: quadros quase juntos (o canvas do Chrome gera alguns) nao
    # viram instantes repetidos na saida nula, o que o FFmpeg acusaria como erro do muxer
    d = subprocess.run([ffmpeg, "-v", "error", "-xerror", *f, "-i", file_path, "-fps_mode", "passthrough",
                        "-enc_time_base", "demux", "-f", "null", "-"], capture_output=True, text=True)
    errors_list = (d.stderr.strip() + ("\n" + p.stderr.strip() if p.stderr.strip() else "")).strip()
    if d.returncode != 0 and not errors_list:
        errors_list = "ffmpeg exited with %d" % d.returncode
    return {"codec": s.get("codec_name"), "width": s.get("width"), "height": s.get("height"),
            "frames": int(s.get("nb_read_frames") or 0), "errors": errors_list}
