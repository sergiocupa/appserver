#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Pacotes RTP de referencia (etapa 7.3), feitos pelo muxer rtp do FFmpeg, que e uma
#  implementacao independente da nossa: o grupo de teste Referencia confere que o nosso
#  desempacotador remonta deles exatamente o pivo.
#
#  Pivo de video: as amostras do CTest (test/data/media/h264.264, h265.265, vp8.ivf, vp9.ivf,
#  av1.ivf; generate_samples.py, 30 quadros/s). Pivo de audio: feito aqui, um tom de 1 kHz:
#  Opus de 20 ms (Ogg; os pacotes vao para opus_pivot.bin no formato da 4.5: tamanho de 4 bytes
#  little-endian + carga) e G.711 a 8 kHz (pcmu_pivot.raw, pcma_pivot.raw).
#
#  Cada formato vira test/data/rtp_ref/<formato>.bin (registros 'R' + tamanho de 2 bytes
#  big-endian + pacote, o formato das capturas do Chrome) e <formato>.sdp (o SDP do FFmpeg).
#  SSRC, sequencia inicial e payload type sao fixos (tabela FORMATOS; a sequencia comeca perto
#  do fim para passar pela volta de 65535 a 0), e o gerador confere o que gravou: versao 2,
#  SSRC e PT pedidos, sequencia sem buraco, um marcador e um timestamp por quadro, passo de
#  3000 (90 kHz a 30 quadros/s) no video, 960 no Opus, bytes de carga no G.711. O envio e por
#  UDP em loopback: se faltar pacote, repete ate 3 vezes.
#
#  uso: python generate_rtp_ref.py            (chamado pelo prepare_data.py, que acha o FFmpeg)

import os, socket, struct, subprocess, sys, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
MEDIA = os.path.join(ROOT, "test", "data", "media")
DESTINATION = os.path.join(ROOT, "test", "data", "rtp_ref")
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, "test", "interop"))
import ffmpeg_media                    # noqa: E402
from generate_audio45 import ogg_packets   # noqa: E402

INITIAL_SEQ = 65500
MAX_LOAD = 1200                       # pkt_size do FFmpeg conta o cabecalho RTP de 12 bytes

# nome, payload type, SSRC, entrada do FFmpeg (pivo), tipo
FORMATS = [
    ("h264", 96,  0x52450001, ["-f", "h264", "-framerate", "30", "-i", os.path.join(MEDIA, "h264.264")], "video"),
    ("h265", 97,  0x52450002, ["-f", "hevc", "-framerate", "30", "-i", os.path.join(MEDIA, "h265.265")], "video"),
    ("vp8",  98,  0x52450003, ["-i", os.path.join(MEDIA, "vp8.ivf")], "video"),
    ("vp9",  99,  0x52450004, ["-i", os.path.join(MEDIA, "vp9.ivf")], "video"),
    ("av1",  100, 0x52450005, ["-i", os.path.join(MEDIA, "av1.ivf")], "video"),
    ("opus", 111, 0x52450006, ["-i", os.path.join(DESTINATION, "opus_pivot.ogg")], "opus"),
    ("pcmu", 0,   0x52450007, ["-f", "mulaw", "-ar", "8000", "-ac", "1", "-i", os.path.join(DESTINATION, "pcmu_pivot.raw")], "g711"),
    ("pcma", 8,   0x52450008, ["-f", "alaw", "-ar", "8000", "-ac", "1", "-i", os.path.join(DESTINATION, "pcma_pivot.raw")], "g711"),
]


class Failure(Exception):
    pass


def run_(ffmpeg, args):
    p = subprocess.run([ffmpeg, "-hide_banner", "-v", "error", "-y", *args], capture_output=True)
    if p.returncode != 0:
        raise Failure("ffmpeg %s: %s" % (" ".join(args[-3:]), p.stderr.decode(errors="replace").strip()[-400:]))
    return p.stdout


def audio_pivots(ffmpeg):
    """Opus (Ogg + pacotes) e G.711 cru, de 2 s de tom de 1 kHz."""
    ogg = os.path.join(DESTINATION, "opus_pivot.ogg")
    run_(ffmpeg, ["-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=48000:duration=2", "-c:a", "libopus",
                  "-application", "lowdelay", "-frame_duration", "20", "-b:a", "32k", "-f", "ogg", ogg])
    pac = list(ogg_packets(open(ogg, "rb").read()))[2:]          # tira OpusHead e OpusTags
    with open(os.path.join(DESTINATION, "opus_pivot.bin"), "wb") as f:
        for p in pac:
            f.write(struct.pack("<I", len(p)) + p)
    for name, codec in (("pcmu", "pcm_mulaw"), ("pcma", "pcm_alaw")):
        run_(ffmpeg, ["-f", "lavfi", "-i", "sine=frequency=1000:sample_rate=8000:duration=1", "-c:a", codec,
                      "-f", codec.split("_")[1], os.path.join(DESTINATION, name + "_pivot.raw")])
    return pac


def pivot_frames(name):
    """Quantos quadros o pivo de video tem (AUD no H.26x, registros no IVF)."""
    if name in ("h264", "h265"):
        b = open(os.path.join(MEDIA, name + ".264" if name == "h264" else name + ".265"), "rb").read()
        n, i = 0, 0
        while True:
            i = b.find(b"\x00\x00\x01", i)
            if i < 0 or i + 3 >= len(b):
                return n
            t = b[i + 3] & 0x1F if name == "h264" else (b[i + 3] >> 1) & 0x3F
            n += t == (9 if name == "h264" else 35)
            i += 3
    b = open(os.path.join(MEDIA, name + ".ivf"), "rb").read()
    i, n = struct.unpack_from("<H", b, 6)[0], 0
    while i + 12 <= len(b):
        i += 12 + struct.unpack_from("<I", b, i)[0]
        n += 1
    return n


def receive(ffmpeg, pt, ssrc, input_data, sdp):
    """Empacota pelo FFmpeg para uma porta UDP local e devolve os pacotes na ordem de chegada."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    packets, end = [], threading.Event()

    def read_():
        s.settimeout(0.2)
        while True:
            try:
                packets.append(s.recv(65536))
            except socket.timeout:
                if end.is_set():
                    return
    t = threading.Thread(target=read_, daemon=True)
    t.start()
    try:
        run_(ffmpeg, [*input_data, "-map", "0", "-c", "copy", "-strict", "experimental", "-f", "rtp",
                      "-rtpflags", "skip_rtcp", "-ssrc", str(ssrc), "-seq", str(INITIAL_SEQ), "-payload_type", str(pt),
                      "-sdp_file", sdp, "rtp://127.0.0.1:%d?pkt_size=%d" % (port, MAX_LOAD)])
        time.sleep(0.3)
    finally:
        end.set()
        t.join()
        s.close()
    return packets


def check(name, kind, pt, ssrc, pac, opus):
    """Motivo do problema, ou None se os pacotes estao como pedidos."""
    if not pac:
        return "no packet"
    prev_seq, ts = None, []
    markers = 0
    for k, p in enumerate(pac):
        if len(p) < 12 or p[0] >> 6 != 2:
            return "packet %d is not RTP version 2" % k
        if p[0] & 0x20 or p[0] & 0x10 or p[0] & 0x0F:
            return "packet %d with padding, extension or CSRC" % k
        if p[1] & 0x7F != pt or struct.unpack_from(">I", p, 8)[0] != ssrc:
            return "packet %d with PT %d and SSRC %08x" % (k, p[1] & 0x7F, struct.unpack_from(">I", p, 8)[0])
        seq = struct.unpack_from(">H", p, 2)[0]
        if k == 0 and seq != INITIAL_SEQ:
            return "sequence starts at %d" % seq
        if prev_seq is not None and seq != (prev_seq + 1) & 0xFFFF:
            return "sequence gap: %d after %d" % (seq, prev_seq)
        prev_seq = seq
        if len(p) > MAX_LOAD:
            return "packet %d with %d bytes" % (k, len(p))
        markers += p[1] >> 7
        t = struct.unpack_from(">I", p, 4)[0]
        if not ts or ts[-1] != t:
            ts.append(t)
    steps_list = {(b - a) & 0xFFFFFFFF for a, b in zip(ts, ts[1:])}
    if kind == "video":
        q = pivot_frames(name)
        if markers != q or len(ts) != q:
            return "%d markers and %d timestamps for %d frames of the pivot" % (markers, len(ts), q)
        # H.26x cru: o FFmpeg arredonda 1/30 s para 90 kHz e alterna 2999 e 3000
        if not steps_list <= {2999, 3000, 3001}:
            return "timestamp steps %s (expected 3000 +-1)" % sorted(steps_list)
    elif kind == "opus":
        if len(pac) != len(opus) or any(p[12:] != o for p, o in zip(pac, opus)):
            return "%d packets for %d of the pivot (or different payload)" % (len(pac), len(opus))
        if steps_list != {960}:
            return "timestamp steps %s (expected 960)" % sorted(steps_list)
    else:
        raw = open(os.path.join(DESTINATION, name + "_pivot.raw"), "rb").read()
        if b"".join(p[12:] for p in pac) != raw:
            return "the sum of the payloads is not the pivot"
        for a, b in zip(pac, pac[1:]):
            if (struct.unpack_from(">I", b, 4)[0] - struct.unpack_from(">I", a, 4)[0]) & 0xFFFFFFFF != len(a) - 12:
                return "timestamp does not advance by the number of samples"
    return None


def main():
    ffmpeg, _ = ffmpeg_media.find()
    if not ffmpeg:
        print("generate_rtp_ref: ffmpeg not found (WRTC_FFMPEG or PATH)")
        return 1
    os.makedirs(DESTINATION, exist_ok=True)
    try:
        opus = audio_pivots(ffmpeg)
        for name, pt, ssrc, input_data, kind in FORMATS:
            sdp = os.path.join(DESTINATION, name + ".sdp")
            reason = "did not try"
            for attempt in range(3):
                pac = receive(ffmpeg, pt, ssrc, input_data, sdp)
                reason = check(name, kind, pt, ssrc, pac, opus)
                if reason is None:
                    break
            if reason:
                raise Failure("%s: %s" % (name, reason))
            with open(os.path.join(DESTINATION, name + ".bin"), "wb") as f:
                for p in pac:
                    f.write(b"R" + struct.pack(">H", len(p)) + p)
            print("%-5s %3d packets, PT %3d, SSRC %08x, %d attempt(s)" % (name, len(pac), pt, ssrc, attempt + 1))
    except Failure as e:
        print("gera_rtp_ref:", e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
