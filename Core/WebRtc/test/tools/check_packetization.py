#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Validador nos -> FFmpeg (etapa 7.5): o caso Reference.FfmpegReadsOurPacketization grava
#  test/data/generated/ours_<formato>.bin com os pacotes do NOSSO empacotador sobre o pivo
#  (registros 'R' + tamanho de 2 bytes + pacote); aqui cada arquivo vai por UDP em loopback ao
#  FFmpeg, que le um SDP e remonta com -c copy (Annex-B no H.26x, IVF no VP8/AV1, Ogg no Opus).
#  O que ele remonta tem de ser o pivo: as mesmas NALs (H.26x, menos o AUD), os mesmos OBUs
#  (AV1, sem delimitador temporal), os mesmos quadros byte a byte (VP8), os mesmos pacotes (Opus).
#
#  VP9 fica de fora (10/11): o FFmpeg N-121735 nao remonta VP9 de RTP nem com os pacotes que ele
#  mesmo fez (o depacotador dele e marcado como experimental; "Error during demuxing", saida
#  vazia, mesmo com o fluxo repetido depois da analise). O VP9 segue conferido no sentido
#  FFmpeg -> nos (Reference.Vp9FromFfmpeg) e com o Chrome (capturas e casos Interop).
#
#  WSL with the repository under /mnt, or without FFmpeg: the Windows Python does the work
#  (same data folder and same FFmpeg as prepare_data.py).
#
#  uso: python check_packetization.py [formato ...]     (padrao: os cinco)
#  saida: 0 todos iguais ao pivo, 1 algum diferente ou o FFmpeg nao remontou

import os, platform, shutil, socket, struct, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
DATA = os.path.join(ROOT, "test", "data")
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "test", "interop"))
import ffmpeg_media                    # noqa: E402
from generate_audio45 import ogg_packets   # noqa: E402

# formato: (linha m=, rtpmap, fmtp, formato de saida do FFmpeg, pivo)
FORMATS = {
    "h264": ("video", 96, "H264/90000", "packetization-mode=1", "h264", "media/h264.264"),
    "h265": ("video", 97, "H265/90000", None, "hevc", "media/h265.265"),
    "vp8":  ("video", 98, "VP8/90000", None, "ivf", "media/vp8.ivf"),
    "av1": ("video", 100, "AV1/90000", None, "ivf", "media/av1.ivf"),
    "opus": ("audio", 111, "opus/48000/2", None, "ogg", "rtp_ref/opus_pivot.bin"),
}


def nals(b):
    """NALs de um Annex-B, sem o codigo de inicio (e sem os zeros que sobram no fim de cada uma)."""
    pos, i = [], 0
    while True:
        i = b.find(b"\x00\x00\x01", i)
        if i < 0: break
        pos.append(i + 3); i += 3
    output = []
    for k, p in enumerate(pos):
        end = pos[k + 1] - 3 if k + 1 < len(pos) else len(b)
        output.append(b[p:end].rstrip(b"\x00"))
    return output


def ivf(b):
    if b[:4] != b"DKIF": return None
    i, q = struct.unpack_from("<H", b, 6)[0], []
    while i + 12 <= len(b):
        t = struct.unpack_from("<I", b, i)[0]
        q.append(b[i + 12:i + 12 + t]); i += 12 + t
    return q


def leb128(b, i):
    v, k = 0, 0
    while True:
        c = b[i]; i += 1
        v |= (c & 0x7F) << (7 * k); k += 1
        if not c & 0x80: return v, i


def obus(b):
    """(tipo, extensao, carga) de cada OBU, sem delimitador temporal (2) e lista de tiles (8)."""
    i, output = 0, []
    while i < len(b):
        h = b[i]; kind = (h >> 3) & 0x0F; ext = h & 0x04; has_size = h & 0x02
        j = i + 1 + (1 if ext else 0)
        if has_size:
            t, j = leb128(b, j)
        else:
            t = len(b) - j
        if kind not in (2, 8):
            output.append((kind, b[i + 1] if ext else None, b[j:j + t]))
        i = j + t
    return output


def opus_pivot(b):
    i, q = 0, []
    while i + 4 <= len(b):
        t = struct.unpack_from("<I", b, i)[0]
        q.append(b[i + 4:i + 4 + t]); i += 4 + t
    return q


def compara(name, ffmpeg_output, pivot):
    f = FORMATS[name]
    if name in ("h264", "h265"):
        kind = (lambda n: n[0] & 0x1F) if name == "h264" else (lambda n: (n[0] >> 1) & 0x3F)
        aud = 9 if name == "h264" else 35
        # AUD fora da comparacao: e opcional no RTP (RFC 6184/7798) e o fecho() manda um a mais.
        # A copia dos parametros que o quadro-chave leva (8.5: SPS/PPS/VPS repetidos num pacote
        # proprio antes da primeira fatia) o FFmpeg entrega como veio: o parametro igual a um ja
        # visto desde a ultima fatia sai da comparacao (o pivo nao tem repetidos)
        param = (7, 8) if name == "h264" else (32, 33, 34)
        slice_ = (lambda t: 1 <= t <= 5) if name == "h264" else (lambda t: t <= 31)

        def without_copy(items_list):
            out, seen_ones = [], []
            for n in items_list:
                t = kind(n)
                if t in param:
                    if n in seen_ones:
                        continue
                    seen_ones.append(n)
                elif slice_(t):
                    seen_ones = []
                out.append(n)
            return out
        a = without_copy([n for n in nals(pivot) if kind(n) != aud])
        b = without_copy([n for n in nals(ffmpeg_output) if kind(n) != aud])
        if a != b:
            k = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            return "%d NALs in the pivot, %d in FFmpeg; first difference at NAL %d" % (len(a), len(b), k)
        return None
    if f[4] == "ivf":
        a, b = ivf(pivot), ivf(ffmpeg_output)
        if b is None: return "FFmpeg did not write IVF"
        if name == "av1":
            a, b = [obus(x) for x in a], [obus(x) for x in b]
        if a != b:
            k = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            return "%d frames in the pivot, %d in FFmpeg; first difference at frame %d" % (len(a), len(b), k)
        return None
    a = opus_pivot(pivot)
    b = list(ogg_packets(ffmpeg_output))[2:]
    if a != b:
        return "%d Opus packets in the pivot, %d in FFmpeg" % (len(a), len(b))
    return None


def pair_port():
    """Par de portas (RTP par, RTCP impar) livre do jeito que o FFmpeg faz o bind: em todos os
    enderecos (a maquina pode ter a porta tomada so num deles)."""
    for _ in range(50):
        s1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s1.bind(("", 0)); p = s1.getsockname()[1] & ~1; s1.close()
        try:
            a = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); a.bind(("", p))
            b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); b.bind(("", p + 1))
            a.close(); b.close()
            return p
        except OSError:
            continue
    raise RuntimeError("no free pair of ports")


def pivot_frames(name):
    pivot = open(os.path.join(DATA, FORMATS[name][5]), "rb").read()
    if name == "opus":
        return len(opus_pivot(pivot))
    if name in ("h264", "h265"):
        aud = (lambda n: n[0] & 0x1F == 9) if name == "h264" else (lambda n: (n[0] >> 1) & 0x3F == 35)
        return sum(1 for n in nals(pivot) if n and aud(n))
    return len(ivf(pivot))


def listening(port, pid):
    """O processo 'pid' tem um socket UDP nesta porta? Pela tabela do sistema, sem tocar na porta
    (10/11: sondar com um datagrama fazia o bind do FFmpeg falhar em metade das vezes no Windows)."""
    if os.name == "nt":
        out = subprocess.run(["netstat", "-ano", "-p", "UDP"], capture_output=True, text=True, errors="replace").stdout
        return any(l.split()[1].endswith(":%d" % port) and l.split()[-1] == str(pid) for l in out.splitlines()
                   if len(l.split()) >= 4 and l.split()[0] == "UDP")
    out = subprocess.run(["ss", "-ulnpH"], capture_output=True, text=True, errors="replace").stdout
    return any((":%d " % port) in l + " " and ("pid=%d," % pid) in l for l in out.splitlines())


def wait_listening(port, ff, limit=20.0):
    """Ate o FFmpeg abrir a porta do RTP."""
    end = time.time() + limit
    while time.time() < end and ff.poll() is None:
        if listening(port, ff.pid):
            time.sleep(0.3)        # folga para ele terminar de montar a entrada
            return
        time.sleep(0.1)


def wait_stop(output, ff, limit=20.0):
    """Ate o arquivo de saida parar de crescer por 1 s (o FFmpeg terminou o que estava na fila)."""
    end, size, since = time.time() + limit, -1, time.time()
    time.sleep(0.5)
    while time.time() < end and ff.poll() is None:
        t = os.path.getsize(output) if os.path.isfile(output) else 0
        if t != size:
            size, since = t, time.time()
        elif t > 0 and time.time() - since >= 1.0:
            return
        time.sleep(0.1)


def closing(name, last):
    """H.26x: o FFmpeg so solta um quadro quando ve o comeco do proximo. Um pacote a mais, so com
    um AUD (a comparacao ignora AUD), no timestamp seguinte, faz sair o ultimo quadro do pivo."""
    if name not in ("h264", "h265"):
        return None
    seq = (struct.unpack_from(">H", last, 2)[0] + 1) & 0xFFFF
    ts = (struct.unpack_from(">I", last, 4)[0] + 3000) & 0xFFFFFFFF
    aud = b"\x09\xf0" if name == "h264" else b"\x46\x01\x50"
    return bytes([0x80, 0x80 | last[1] & 0x7F]) + struct.pack(">HI", seq, ts) + last[8:12] + aud


def one(ffmpeg, name, tmp):
    media_data, pt, rtpmap, fmtp, fmt_name, pivot_rel = FORMATS[name]
    packets, b, i = [], open(os.path.join(DATA, "generated", "ours_%s.bin" % name), "rb").read(), 0
    while i + 3 <= len(b):
        t = (b[i + 1] << 8) | b[i + 2]
        if b[i:i + 1] == b"R": packets.append(b[i + 3:i + 3 + t])
        i += 3 + t
    n_ours = len(packets)
    extra = closing(name, packets[-1]) if packets else None
    if extra: packets.append(extra)
    port = pair_port()
    sdp = os.path.join(tmp, name + ".sdp")
    lines = ["v=0", "o=- 0 0 IN IP4 127.0.0.1", "s=nosso", "c=IN IP4 127.0.0.1", "t=0 0",
              "m=%s %d RTP/AVP %d" % (media_data, port, pt), "a=rtpmap:%d %s" % (pt, rtpmap)]
    if fmtp: lines.append("a=fmtp:%d %s" % (pt, fmtp))
    open(sdp, "w", newline="\r\n").write("\n".join(lines) + "\n")
    output = os.path.join(tmp, name + "." + fmt_name)
    ff = subprocess.Popen([ffmpeg, "-hide_banner", "-v", "warning", "-nostats", "-protocol_whitelist", "file,udp,rtp",
                           "-strict", "experimental", "-analyzeduration", "500000", "-reorder_queue_size", "0", "-i", sdp,
                           "-map", "0", "-c", "copy", "-flush_packets", "1",
                           # para sozinho no ultimo quadro do pivo, com o arquivo fechado direito
                           "-frames:v" if media_data == "video" else "-frames:a", str(pivot_frames(name)),
                           "-f", fmt_name, "-y", output],
                          stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    wait_listening(port, ff)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for p in packets:
        s.sendto(p, ("127.0.0.1", port))
        time.sleep(0.002)
    s.close()
    wait_stop(output, ff)
    try:
        # o FFmpeg so le o 'q' entre um datagrama e outro: datagramas de 1 byte (descartados) o acordam
        if ff.poll() is None:
            try:
                ff.stdin.write(b"q"); ff.stdin.flush()
            except OSError:
                pass                # saiu entre o poll e a escrita
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        for _ in range(20):
            if ff.poll() is not None: break
            s.sendto(b"\x00", ("127.0.0.1", port)); time.sleep(0.1)
        s.close()
        _, error = ff.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        ff.kill(); _, error = ff.communicate()
    error = error.decode(errors="replace").strip()
    if not os.path.isfile(output) or not os.path.getsize(output):
        return "FFmpeg wrote nothing (%s)" % error[-400:], n_ours
    reason = compara(name, open(output, "rb").read(), open(os.path.join(DATA, pivot_rel), "rb").read())
    if reason and error:
        reason += " | FFmpeg: " + error[-400:].replace("\n", " / ")
    return reason, n_ours


def main():
    if sys.platform.startswith("linux") and "microsoft" in platform.release().lower() and (HERE.startswith("/mnt/") or not ffmpeg_media.find()[0]):
        py = shutil.which("python.exe") or shutil.which("py.exe")
        if py:
            path = subprocess.run(["wslpath", "-w", os.path.abspath(__file__)], capture_output=True, text=True).stdout.strip()
            return subprocess.run([py, path, *sys.argv[1:]]).returncode
    ffmpeg, _ = ffmpeg_media.find()
    if not ffmpeg:
        print("check_packetization: ffmpeg not found (WRTC_FFMPEG or PATH)")
        return 1
    bad_ones = 0
    with tempfile.TemporaryDirectory(prefix="wrtc-ref-") as tmp:
        for name in sys.argv[1:] or list(FORMATS):
            for attempt in range(3):
                reason, n = one(ffmpeg, name, tmp)
                # porta tomada entre a escolha e o bind do FFmpeg (WSAEADDRINUSE): outra porta
                if not reason or "bind failed" not in reason:
                    break
            print("  %-5s %s" % (name, "ok, FFmpeg rebuilt the pivot (%d packets of ours)" % n if reason is None else "DIFERE: " + reason))
            bad_ones += reason is not None
    return 1 if bad_ones else 0


if __name__ == "__main__":
    sys.exit(main())
