#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.6: matriz de modos com o Chrome real. Cada combinacao roda nos dois papeis de oferta
#  e passa pelos testes de 4.3 a 4.5; o que o Chrome instalado nao oferece sai PULADO, com o
#  motivo (lido das capacidades dele, RTCRtpSender/Receiver.getCapabilities).
#
#   video servidor -> Chrome (4.3): H.264 Constrained Baseline, Baseline, Main e High; VP8; VP9;
#       AV1; H.265. Cada quadro que chega na trilha e lido (MediaStreamTrackProcessor): sequencia
#       0..N-1 sem buraco, resolucao, taxa e nenhum congelamento; getStats confirma o codec e
#       os quadros decodificados sem descarte.
#   video Chrome -> servidor (4.4): os mesmos, no que o Chrome manda. Quadros remontados pela
#       ponta C e decodificados pelo MediaGateway (VP8 desde 16/11, conferido tambem com o FFmpeg);
#       numeros continuos; a meta de taxa do Chrome sobe com o TWCC.
#   audio, nos dois sentidos (4.5): Opus mono e estereo, PCMU e PCMA, com o video H.264 dos
#       quadros claros: defasagem dentro de +-40 ms; no estereo, cada bipe no canal certo.
#   resolucao e taxa por direcao: o servidor manda 640x360 a 30 enquanto o Chrome manda a camera
#       320x180 a 15, na mesma conexao.
#
#  uso: python matrix.py [--only video-saida|video-entrada|audio|direcoes] [--codec nome] [--role chrome|server]
#  saida: results/matriz-46.json e o resumo; codigo 0 se nenhuma combinacao oferecida falhou.

import argparse
import json
import statistics
import struct
import subprocess
import sys
import time
from pathlib import Path

from signaling import Bridge, server, EXE, ROOT
from browser import Browser, find_browser, Failure

HERE = Path(__file__).resolve().parent
MEDIA = ROOT / "Core/WebRtc/test/data/media"
TOOLS_DIR = ROOT / "x64/Release/tools"
RES = HERE / "results"

# nome, codec da ponta, perfil (hexa), arquivo, fps, (mime, trecho do fmtp no Chrome)
VIDEO = [
    ("H.264 Constrained Baseline", "h264", "0",  "marked_h264.264",      15, ("video/h264", "profile-level-id=42e01f")),
    ("H.264 Baseline",             "h264", "42", "marked_h264.264",      15, ("video/h264", "profile-level-id=42001f")),
    ("H.264 Main",                 "h264", "4d", "marked_h264_main.264", 10, ("video/h264", "profile-level-id=4d00")),
    ("H.264 High",                 "h264", "64", "marked_h264_high.264", 10, ("video/h264", "profile-level-id=6400")),
    ("VP8",                        "vp8",  "0",  "marked_vp8.ivf",       10, ("video/vp8", None)),
    ("VP9 profile 0",               "vp9",  "0",  "marked_vp9.ivf",       10, ("video/vp9", "profile-id=0")),
    ("AV1",                        "av1",  "0",  "marked_av1.ivf",       10, ("video/av1", None)),
    ("H.265",                      "h265", "0",  "marked_h265.265",      10, ("video/h265", None)),
]
AUDIO = [
    ("Opus mono",    "opus",  "beeps_opus.bin",         "audio/opus", 1),
    ("Opus stereo", "opus2", "beeps_opus_stereo.bin", "audio/opus", 2),
    ("PCMU",         "pcmu",  "beeps_pcmu.bin",         "audio/pcmu", 1),
    ("PCMA",         "pcma",  "beeps_pcma.bin",         "audio/pcma", 1),
]
EXTRAS = ["--allow-loopback-in-peer-connection", "--autoplay-policy=no-user-gesture-required"]
CAMERA = ["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream",
          f"--use-file-for-fake-video-capture={MEDIA / 'camera44.y4m'}"]
FREE_MICROPHONE = {"channelCount": 2, "echoCancellation": False, "noiseSuppression": False, "autoGainControl": False}


def has(caps, mime, fmtp):
    """O Chrome tem o codec (e o trecho do fmtp) nessa lista de capacidades?"""
    return any(c["mimeType"].lower() == mime and (not fmtp or fmtp in (c.get("sdpFmtpLine") or "")) for c in caps)


def capacidades(browser):
    with Browser(browser, url="about:blank") as nav:
        v = nav.version()
        caps = nav.cdp.js("({vs: RTCRtpSender.getCapabilities('video').codecs, vr: RTCRtpReceiver.getCapabilities('video').codecs,"
                          " as: RTCRtpSender.getCapabilities('audio').codecs, ar: RTCRtpReceiver.getCapabilities('audio').codecs})")
    return v, caps


class Session:
    """Ponta C + HTTP + Chrome headless; 'prepara' manda os comandos de midia a ponta antes."""

    def __init__(self, name, role, browser, extras, prepare, args_ponta=()):
        self.bridge = Bridge(RES / f"matriz-{name}-{role}.log", args_ponta)
        self.http = None
        self.nav = None
        try:
            self.bridge.wait_for("P")
            for cmd, arg in prepare:
                self.bridge.send_cmd(cmd, arg)
                self.bridge.wait_for(cmd)
            self.counts = {}
            self.http, self.thread = server(self.bridge, self.counts)
            url = f"http://127.0.0.1:{self.http.server_address[1]}/"
            self.nav = Browser(browser, extras=EXTRAS + extras, url=url).__enter__()
        except BaseException:
            self.close_fn()
            raise

    def js(self, expr, wait_for=True):
        return self.nav.cdp.js(expr, wait_for=wait_for)

    def result_(self, var, seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            r = self.js(f"window.{var}")
            if r is not None:
                return r
            time.sleep(0.5)
        return None

    def close_fn(self):
        console = []
        if self.nav:
            try:
                console = self.nav.cdp.errors_list()
            except Exception:
                pass
            self.nav.__exit__(None, None, None)
            self.nav = None
        if self.http:
            self.http.shutdown()
            self.http.server_close()
            self.thread.join(timeout=2)
            self.http = None
        self.bridge.close_fn()
        return console


def connected_ok(r):
    sig = (r or {}).get("signaled", {})
    return sig.get("browserState") == "connected" and sig.get("serverConnected")


def without_repeats(nums):
    return [n for i, n in enumerate(nums) if i == 0 or n != nums[i - 1]]


# ------------------------------------------------------------------ servidor -> Chrome

def check_output(r, total, fps, width, height, mime, fmtp):
    errors_list = []
    frames = r.get("frames", [])
    nums = without_repeats([f["number"] for f in frames])
    if nums != list(range(total)):
        remaining = sorted(set(range(total)) - set(nums))
        errors_list.append(f"sequencia: {len(nums)} numbers, missing{remaining[:12]}, ordem {nums[:8]}...")
    dims = {(f["w"], f["h"]) for f in frames}
    if dims != {(width, height)}:
        errors_list.append(f"resolution {sorted(dims)}, esperada {width}x{height}")
    unicos = [f for i, f in enumerate(frames) if i == 0 or f["number"] != frames[i - 1]["number"]]
    if len(unicos) > 2:
        dt = (unicos[-1]["now"] - unicos[1]["now"]) / 1000
        rate = (len(unicos) - 2) / dt if dt > 0 else 0
        largest = max(b["now"] - a["now"] for a, b in zip(unicos[1:], unicos[2:]))
        r["rate"] = round(rate, 2)
        r["max_interval_ms"] = round(largest, 1)
        if not fps * 0.75 <= rate <= fps * 1.25:
            errors_list.append(f"rate {rate:.1f} frames/s, expected{fps}")
        if largest > 4 * 1000 / fps:
            errors_list.append(f"froze {largest:.0f} ms between frames")
    stats = r.get("stats", [])
    st = stats[0] if len(stats) == 1 else {}
    codec = st.get("codec") or {}
    if (codec.get("mimeType") or "").lower() != mime or (fmtp and fmtp not in (codec.get("sdpFmtpLine") or "")):
        errors_list.append(f"codec in Chrome{codec}, expected{mime} {fmtp or ''}")
    if st.get("framesDecoded", 0) < total or st.get("framesDropped", 1) != 0:
        errors_list.append(f"getStats: {st}")
    return errors_list


def video_output(item, role, browser, extras=None, file_path=None, fps=None, total=60, dims=(320, 180), with_camera=False):
    name, codec, profile, arq, fps0, (mime, fmtp) = item
    file_path, fps = file_path or arq, fps or fps0
    prepare = [("V", f"{codec} {profile} {file_path} {fps}")]
    if with_camera:
        prepare.append(("U", "h264 0"))
    s = Session(f"vsaida-{codec}{profile}", role, browser, extras or [], prepare)
    errors_list, r = [], None
    try:
        if with_camera:
            s.js(f"window.midVideo46 = '0'; window.midCamera46 = {json.dumps('1' if role == 'server' else '')};")
        s.js(f"window.startVideoOut46({json.dumps(role)}, {total}, {int(total * 1000 / fps) + 8000}, {json.dumps(with_camera)})", wait_for=False)
        r = s.result_("result46", int(total / fps) + 40)
    finally:
        console = s.close_fn()
    if r is None:
        return ["the test did not finish"], r
    if r.get("error"):
        return [r["error"]], r
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], r
    errors_list += check_output(r, total, fps, dims[0], dims[1], mime, fmtp)
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, r


# ------------------------------------------------------------------ Chrome -> servidor

def frames_received(path):
    data = path.read_bytes()
    pos, q = 0, []
    while pos + 4 <= len(data):
        n = struct.unpack_from("<I", data, pos)[0]
        q.append(data[pos + 4:pos + 4 + n])
        pos += 4 + n
    return q


def decode_ffmpeg_vp8(path, width=320, height=180):
    """VP8 pelo FFmpeg, para conferir o MediaGateway: IVF montado dos quadros recebidos."""
    q = frames_received(path)
    ivf = bytearray(b"DKIF" + struct.pack("<HHIHHIIII", 0, 32, 0x30385056, width, height, 90000, 1, len(q), 0))
    for i, x in enumerate(q):
        ivf += struct.pack("<IQ", len(x), i) + x
    p = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "ivf", "-i", "pipe:0", "-f", "rawvideo",
                        "-pix_fmt", "gray", "pipe:1"], input=bytes(ivf), capture_output=True, timeout=60)
    if p.returncode:
        raise RuntimeError("FFmpeg VP8: " + p.stderr.decode("utf-8", "replace")[-300:])
    t = width * height
    nums = []
    for k in range(len(p.stdout) // t):
        y = p.stdout[k * t:(k + 1) * t]
        nums.append(sum(1 << b for b in range(12) if y[90 * width + 25 + b * 24] > 128))
    return nums, f"{width}x{height}"


def decode(codec, path):
    if codec == "vp8":
        # o MediaGateway decodifica (16/11); o FFmpeg confere: os numeros tem de ser os mesmos
        nums, dims = decode_mediagateway(codec, path)
        ref, _ = decode_ffmpeg_vp8(path)
        if nums != ref:
            k = next((i for i, (a, b) in enumerate(zip(nums, ref)) if a != b), min(len(nums), len(ref)))
            raise RuntimeError(f"VP8: o MediaGateway e o FFmpeg discordam ({len(nums)} e {len(ref)} frames; first difference at{k})")
        return nums, dims
    return decode_mediagateway(codec, path)


def decode_mediagateway(codec, path):
    p = subprocess.run([str(TOOLS_DIR / "decode_video.exe"), str(path), codec], capture_output=True, text=True, cwd=str(ROOT), timeout=60)
    if p.returncode:
        raise RuntimeError(f"MediaGateway ({codec}): code {p.returncode} {p.stderr[-300:]}")
    dims = next((l.split()[1] for l in p.stderr.splitlines() if l.startswith("resolution ")), "?")
    return [int(x.split(",")[1]) for x in p.stdout.splitlines() if "," in x], dims


def contiguous(nums, cycle=150):
    """A camera falsa volta ao 0 no fim do arquivo (e repete o 0 uma vez ao voltar)."""
    return [(a, b) for a, b in zip(nums, nums[1:]) if (b - a) % cycle != 1 and (a, b) != (0, 0)]


def video_input(item, role, browser):
    name, codec, profile, _, _, (mime, fmtp) = item
    s = Session(f"ventrada-{codec}{profile}", role, browser, CAMERA, [("U", f"{codec} {profile}")])
    r = None
    try:
        s.js(f"window.codecFilter46 = {json.dumps({'mime': mime, 'fmtp': fmtp})};")
        s.js(f"window.startInput46({json.dumps(role)}, true, false, 10000)", wait_for=False)
        r = s.result_("result46in", 45)
    finally:
        console = s.close_fn()
    if r is None:
        return ["the test did not finish"], r
    if r.get("error"):
        return [r["error"]], r
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], r
    errors_list = []
    video = [x for x in r.get("rate", []) if x["kind"] == "video"]
    last = video[-1] if video else {}
    codec_c = last.get("codec") or {}
    if (codec_c.get("mimeType") or "").lower() != mime or (fmtp and fmtp not in (codec_c.get("sdpFmtpLine") or "")):
        errors_list.append(f"o Chrome mandou {codec_c}, expected{mime} {fmtp or ''}")
    goals = [x["targetBitrate"] for x in video if x.get("targetBitrate")]
    if len(goals) < 2 or max(goals[1:]) <= goals[0]:
        errors_list.append(f"Chrome target rate did not rise with TWCC:{goals}")
    r["chrome"] = {k: last.get(k) for k in ("framesEncoded", "frameWidth", "frameHeight", "encoderImplementation")}
    try:
        nums, dims = decode(codec, RES / "received.264")
        r["server"] = {"frames": len(nums), "resolution": dims, "first": nums[:4], "latest": nums[-4:],
                         "decoder": "MediaGateway and FFmpeg (same)" if codec == "vp8" else "MediaGateway"}
        if len(nums) < 60:
            errors_list.append(f"so {len(nums)} frames decoded")
        if dims != "320x180":
            errors_list.append(f"resolution on the server{dims}")
        jumps = contiguous(nums)
        if jumps:
            errors_list.append(f"discontinuous numbers: {jumps[:6]}")
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(str(e))
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, r


# ------------------------------------------------------------------ audio (A/V)

# 8.1: o video da sincronia A/V (servidor -> Chrome) vai a 30 qps (mesma volta de 4 s, quadros claros em
# 1, 2 e 3 s). A prova e confere_relogio; a medida pela saida e a calibrada (zero_da_medida) sao informacao
VIDEO_AV = "h264 0 marked_h264_30.264 30"


def fps_av():
    return int(VIDEO_AV.split()[-1]) if VIDEO_AV else 15


def measure_zero(js, fps=None, seconds=20, times=1):
    """8.1: o zero da medida A/V, no mesmo navegador e na mesma taxa de quadros: um par gerado na pagina
    (runCalibraAV81), de uma conexao do Chrome para outra, medido pelo mesmo caminho, sem o desvio da
    propria fonte, a mediana das duas ultimas voltas. Uma calibracao so: duas seguidas na mesma pagina
    deram zeros de 60 a 146 ms e a medida bruta perto de 0 (23/11), sinal de estado que a primeira deixa
    (contexto de audio, conexoes) mexendo na segunda; com uma, o zero ficou entre 16 e 61 ms.
    js(expr, espera=...) e o do navegador (Sessao.js ou cdp.js). Devolve (zero_ms ou None, desvios, ultimo
    resultado bruto)."""
    fps = fps or fps_av()
    all_ones, r = [], None
    for _ in range(times):
        js(f"window.startCalibrateAV81({seconds}, {fps})", wait_for=False)
        end = time.monotonic() + seconds + 30
        r = None
        while time.monotonic() < end:
            r = js("window.resultCalibrate81")
            if r is not None:
                break
            time.sleep(0.5)
        if not r or r.get("error"):
            continue
        d, source = shown_deviations(r), r.get("source") or []
        if None in d or len(d) != len(source) or len(d) < 6:
            continue
        all_ones += [round(x - f, 1) for x, f in zip(d, source)][-6:]
    if not all_ones:
        return None, None, r
    return round(statistics.median(all_ones), 1), all_ones, r


# 8.1: a prova da sincronia A/V (4.5 e 4.6) e o que o servidor anuncia e o que a sincronia do Chrome faz
# com isso, lido nas estatisticas do Chrome. A medida pela saida de audio e pela exibicao (desvios_exibidos)
# fica so como informacao: ela passa pela saida de audio e pelo compositor do Chrome sem janela, que
# mudam dezenas de ms com o estado da maquina (23/11: medida ~35 ms e zero ~30 ms as 03:19; medida ~0 e
# zero 60-80 ms as 04:00, o mesmo codigo), mais do que o limite e do que as melhorias a medir
SR_NTP_MS = 10          # NTP do SR contra o relogio do Chrome (mesma maquina): so o transito
BRIGHT_FRAME_MS = 1     # captura anunciada do quadro claro contra a da fonte (1, 2 e 3 s da volta)
SYNC_MS = 50       # audio na saida contra video na tela, pela sincronia do Chrome: ela nao corrige
                        # abaixo de ~30 ms; medido de -4 a -40 ms em 20 rodadas (23/11)
VIDEO_NTP_CENTER_MS, VIDEO_NTP_MS = -15, 20   # captura que o Chrome tira dos SR para o quadro na tela
                        # contra a anunciada: -9 a -24 ms em 20 rodadas (23/11), o atraso de renderizacao
                        # do Chrome e a entrega antes da tela. SR de video 50 ms fora: -65 e -71 ms
WRAP_MS, START_MS = 4000, 250   # a volta da ponta e a captura do primeiro quadro (signaling.c)


def audio_clock(mime):
    return 8000 if mime and mime.lower() in ("audio/pcmu", "audio/pcma") else 48000


def check_clock(r, events_list, clock_audio, after_ms=8500):
    """8.1: confere, pelo Chrome, o relogio que o servidor anuncia. r: o resultado do runAV46 (relogio,
    srs, flashesRtp); eventos: os da ponta (o 'G' traz o timestamp RTP de video e de audio na captura
    0 da rodada); clock_audio: 48000 ou 8000. Usa a ultima volta (depois de depois_ms da partida).
      1. SR: chegam nas duas trilhas e o NTP deles e o relogio do Chrome (mesma maquina) a menos do transito;
      2. quadros claros: o timestamp RTP que o Chrome recebeu e o da captura em 1, 2 e 3 s da volta;
      3. video: a captura que o Chrome tira dos nossos SR para o quadro na tela (estimatedPlayoutTimestamp
         menos a idade do RTP que toca, getSynchronizationSources) e a hora de parede que a ponta anuncia
         para ele (o 'G' traz o NTP da captura 0). Pega SR de video com RTP ou NTP fora do lugar;
      4. sincronia: o Chrome poe o audio na saida e o video na tela com capturas (pelos nossos SR) a
         menos de 50 ms: estimatedPlayoutTimestamp das duas trilhas na mesma leitura.
    O mesmo para o audio fica so como informacao ("audio_ntp_ms"): o Chrome desconta do audio o atraso
    do dispositivo de saida que ele estima, que nao aparece nas estatisticas (o do media-playout,
    "atraso_saida_ms", e outro: 42 ms contra ~26). Que os SR levam cada RTP de audio e de video a
    captura de verdade, e a defasagem A/V tambem, o test_flow.c confere sem o Chrome.
    Devolve (erros, info)."""
    errors_list, info = [], {}
    g = next((e for e in events_list if e["type"] == "G"), None)
    try:
        v = g["text"].split()
        tv, ta, ntp0 = int(v[0]), int(v[1]), float(v[2])
    except (TypeError, ValueError, KeyError, IndexError):
        return ["the side did not announce the RTP timestamp and the NTP of capture 0"], info
    srs = r.get("srs") or {}
    for k in ("audio", "video"):
        s = srs.get(k)
        if not s or (s.get("sentItems") or 0) < 3:
            errors_list.append(f"SR of{k} did not reach Chrome:{s}")
            continue
        info[f"sr_{k}_ms"] = round(s["local"] - s["remote"], 1)
        if abs(info[f"sr_{k}_ms"]) > SR_NTP_MS:
            errors_list.append(f"SR NTP of{k} far from the Chrome clock:{info[f'sr_{k}_ms']} ms")
    fourth = WRAP_MS / 4
    bright_ones = [((x - tv) % 2 ** 32) / 90 for x in (r.get("flashesRtp") or []) if x is not None]
    outside = [round(c, 1) for c in bright_ones
            if abs((c - START_MS + fourth / 2) % fourth - fourth / 2) > BRIGHT_FRAME_MS
            or round((c - START_MS) % WRAP_MS / fourth) % 4 == 0]
    info["brights_capture_ms"] = [round(c, 1) for c in bright_ones]
    if len(bright_ones) < 3 or outside:
        errors_list.append(f"announced capture of the bright frames away from 1, 2 and 3 s of the wrap:{outside or bright_ones}")
    rel = r.get("clock") or []
    if not rel or ta < 0:
        errors_list.append("without the Chrome clock (estimatedPlayoutTimestamp and RTP sources)")
        return errors_list, info
    t0 = min(x["t"] for x in rel)
    ult = [x for x in rel if x["t"] - t0 >= after_ms]
    D = {"audio": [], "video": []}
    by_t = {}
    for x in ult:
        ts0, clk = (ta, clock_audio) if x["k"] == "audio" else (tv, 90000)
        D[x["k"]].append(x["play"] - (x["t"] - x["tf"]) - ((x["rtp"] - ts0) % 2 ** 32) / clk * 1000)
        by_t.setdefault(x["t"], {})[x["k"]] = x["play"]
    sync = [v["audio"] - v["video"] for v in by_t.values() if len(v) == 2]
    delay = (srs.get("output") or {}).get("delay_ms")
    if len(D["audio"]) < 10 or len(D["video"]) < 10 or len(sync) < 10 or delay is None:
        errors_list.append(f"few samples of the Chrome clock in the last wrap:{len(D['audio'])}/{len(D['video'])}/{len(sync)}, output delay{delay}")
        return errors_list, info
    info["output_delay_ms"] = round(delay, 1)
    info["video_ntp_ms"] = round(statistics.median(D["video"]) - ntp0, 1)
    info["audio_ntp_ms"] = round(statistics.median(D["audio"]) - ntp0, 1)
    info["sync_ms"] = round(statistics.median(sync), 1)
    if abs(info["video_ntp_ms"] - VIDEO_NTP_CENTER_MS) > VIDEO_NTP_MS:
        errors_list.append(f"Chrome reads from our SRs a video capture{info['video_ntp_ms']} ms from the announced one"
                     f"(expected{VIDEO_NTP_CENTER_MS} +-{VIDEO_NTP_MS})")
    if abs(info["sync_ms"]) > SYNC_MS:
        errors_list.append(f"Chrome sync: audio at the output{info['sync_ms']} ms from the video on screen (limit{SYNC_MS})")
    return errors_list, info


def shown_deviations(r):
    """Defasagem A/V como se ve e ouve: bipe + latencia de saida do AudioContext (o analisador ve o
    audio antes da saida, e a sincronia do Chrome alinha a saida) menos o instante de exibicao do
    quadro claro (expectedDisplayTime do requestVideoFrameCallback pelo rtpTimestamp; quadro pulado
    pelo compositor herda o mapeamento dos vizinhos). [ms por quadro claro] ou None."""
    lat = r.get("latency") or {}
    l = (lat.get("base") or 0) + (lat.get("output") or 0)
    ex, beeps = r.get("displayed") or [], r.get("beeps") or []
    # 8.1: com a chegada de todos os quadros a trilha, o instante de exibicao do quadro claro e o
    # da chegada dele mais o atraso trilha -> exibicao, a mediana de TODOS os quadros da rodada. A
    # estimativa so pelos vizinhos de cada quadro claro saltava um quadro inteiro (66,7 ms a 15 qps)
    # quando o compositor do headless atrasava alguns quadros: a defasagem ficava estavel numa volta
    # e pulava ~67 ms na seguinte (medido em 17/11: 1,3 -> 68,8 ms no rVFC; 74 -> 75 ms pela trilha)
    track_ = {rt: t for rt, t in (r.get("trackTime") or [])}
    delays = [d - track_[rt] for rt, d in ex if rt in track_]
    if len(delays) >= 20 and r.get("flashes"):
        delay = statistics.median(delays)
        out = []
        for t in r.get("flashes") or []:
            if not beeps:
                out.append(None)
                continue
            b = min(beeps, key=lambda z: abs(z - t))
            out.append(round(b + l - (t + delay), 1))
        return out
    out = []
    for t, rt in zip(r.get("flashes") or [], r.get("flashesRtp") or []):
        viz = [d - x / 90 for x, d in ex if rt is not None and abs(x - rt) < 90 * 600]
        if not viz or not beeps:
            out.append(None)
            continue
        shown = statistics.median(viz) + rt / 90
        b = min(beeps, key=lambda z: abs(z - t))
        out.append(round(b + l - shown, 1))
    return out


def av_saida(item, role, browser):
    """Repete uma vez se a saida de audio do Chrome travou (buffer de audio muito acima do alvo:
    o NetEq acumula enquanto a saida para, e o bipe sai atrasado); a trava fica registrada."""
    errors_list, r = av_saida_uma(item, role, browser)
    st = ((r or {}).get("stats") or [{}])[0]
    if errors_list and st.get("jb") and st.get("jbt") is not None and st["jb"] > st["jbt"] + 30:
        lock = f"Chrome audio output stalled (buffer{st['jb']:.0f} ms, alvo {st['jbt']:.0f} ms); repetido"
        errors_list, r = av_saida_uma(item, role, browser)
        if r is not None:
            r["repeated"] = lock
    return errors_list, r


def av_saida_uma(item, role, browser):
    name, codec, arq, mime, channels = item
    s = Session(f"asaida-{codec}", role, browser, [], [("H", f"{codec} {arq}"), ("V", VIDEO_AV)])
    r = None
    try:
        if channels == 2:
            s.js("window.stereo46 = true;")
        # tres voltas de 4 s; mede a terceira (o Chrome acerta a sincronia pelos nossos SR aos
        # poucos: a primeira volta chega a -64 ou +43 ms, e a segunda ainda desce dentro dela)
        s.js(f"window.startAV46({json.dumps(role)}, {json.dumps(channels == 2)}, 10)", wait_for=False)
        r = s.result_("result46av", 50)
        if r is not None and not r.get("error"):
            r["zero_ms"], r["zero_offsets_ms"], _ = measure_zero(s.js)
    finally:
        console = s.close_fn()
    if r is None:
        return ["the test did not finish"], r
    if r.get("error"):
        return [r["error"]], r
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], r
    errors_list = []
    beeps, flashes = r.get("beeps", []), r.get("flashes", [])
    if len(beeps) != 9 or len(flashes) != 9:
        errors_list.append(f"9 beeps and 9 bright frames expected (three wraps):{len(beeps)}/{len(flashes)}")
    else:
        ex = shown_deviations(r)
        r["first_lap_ms"], r["second_lap_ms"] = ex[:3], ex[3:6]
        r["no_latency_ms"] = [round(a - v, 1) for a, v in zip(beeps[6:], flashes[6:])]   # medida antiga
        beeps, flashes = beeps[6:], flashes[6:]
        r["raw_offsets_ms"] = ex[6:]
        if None in r["raw_offsets_ms"]:
            errors_list.append(f"no display instant for some bright frame:{r['raw_offsets_ms']}")
            r["raw_offsets_ms"] = [0 if x is None else x for x in r["raw_offsets_ms"]]
        # 8.1: so informacao (ver confere_relogio): a medida menos o zero (o proprio Chrome mandando)
        if r.get("zero_ms") is not None:
            r["offsets_ms"] = [round(x - r["zero_ms"], 1) for x in r["raw_offsets_ms"]]
    # 8.1: a prova: o relogio que o servidor anuncia, como o Chrome o le e sincroniza
    e_rel, r["clock_info"] = check_clock(r, s.bridge.events_list, audio_clock(mime))
    errors_list += e_rel
    r.pop("clock", None)   # amostras cruas: so o resumo vai para o relatorio
    if channels == 2 and len(flashes) == 3:
        # bipe 1 so no esquerdo, 2 so no direito, 3 nos dois: em que quadro claro cada canal tocou
        # (so a segunda volta)
        near = lambda ts: sorted({min(range(3), key=lambda k: abs(t - flashes[k])) for t in ts if t > flashes[0] - 500})
        r["channels"] = [near(c) for c in r.get("perChannel", [])]
        if r["channels"] != [[0, 2], [1, 2]]:
            errors_list.append(f"stereo: beeps per channel{r['channels']} (expected left [0, 2], right [1, 2])")
    st = (r.get("stats") or [{}])[0]
    c = st.get("codec") or {}
    if (c.get("mimeType") or "").lower() != mime or (channels == 2 and "stereo=1" not in (c.get("sdpFmtpLine") or "")):
        errors_list.append(f"audio codec in Chrome{c}, expected{mime}{' stereo' if channels == 2 else ''}")
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    if errors_list:   # instantes brutos para diagnostico
        (RES / f"aoutput-failure-{codec}-{role}-{int(time.time())}.json").write_text(json.dumps({"errors": errors_list, "r": r}, ensure_ascii=False), encoding="utf-8")
    return errors_list, r


CAMERA_WRAP_US = 10_066_000   # camera falsa do Chrome: 150 quadros a ~14,9 por segundo


def wraps(video):
    """[(indice, numero)] do decodificador -> {indice: volta}; a volta muda quando o numero cai."""
    out, wrap_, prev = {}, 0, None
    for i, n in video:
        if prev is not None and n < prev - 100:
            wrap_ += 1
        out[i] = wrap_
        prev = n
    return out


def source_deviations(source, bright_srv):
    """Defasagem bipe - quadro claro na origem (camera e microfone falsos, antes do codificador),
    para cada quadro claro que o servidor viu. claros_srv = [(volta, numero)] (15, 30 ou 45).
    O instante do quadro vem no relogio do Chrome (TimeTicks); o do audio, no da pagina. A
    diferenca entre os dois e o menor (timestamp - performance.now na leitura) dos quadros:
    erra para mais so pela demora minima de entrega do quadro (~1 ms). A sonda comeca com a
    camera, entao o primeiro quadro claro dela e o 15 da volta 0."""
    if not source or not source.get("brights") or not source.get("beeps") or not source.get("v_sample"):
        return None
    base = min(t - p for t, p in source["v_sample"])
    c0 = source["brights"][0]
    origin = {}
    for t in source["brights"]:
        wrap_ = int((t - c0 + 500_000) // CAMERA_WRAP_US)
        n = 15 + 15 * round((t - c0 - wrap_ * CAMERA_WRAP_US) / 1_006_600)
        origin[(wrap_, n)] = t - base
    out = []
    for key in bright_srv:
        f = origin.get(tuple(key))
        if f is None:
            out.append(None)
            continue
        b = min(source["beeps"], key=lambda x: abs(x - f))
        out.append((b - f) / 1000 if abs(b - f) < 300000 else None)
    return out


def av_entrada(item, role, browser):
    name, codec, arq, mime, channels = item
    wav = MEDIA / ("camera46_stereo.wav" if channels == 2 else "camera45.wav")
    extras = CAMERA + [f"--use-file-for-fake-audio-capture={wav}"]
    s = Session(f"aentrada-{codec}", role, browser, extras, [("H", f"{codec} {arq}"), ("U", "")])
    r = None
    try:
        if channels == 2:
            s.js(f"window.stereo46 = true; window.audio46 = {json.dumps(FREE_MICROPHONE)};")
        s.js("window.measure46 = true;")
        s.js(f"window.startInput46({json.dumps(role)}, true, true, 16000)", wait_for=False)
        r = s.result_("result46in", 50)
    finally:
        console = s.close_fn()
    if r is None:
        return ["the test did not finish"], r
    if r.get("error"):
        return [r["error"]], r
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], r
    errors_list = []
    audio = [x for x in r.get("rate", []) if x["kind"] == "audio"]
    c = (audio[-1].get("codec") if audio else None) or {}
    if (c.get("mimeType") or "").lower() != mime:
        errors_list.append(f"Chrome sent audio{c}, expected{mime}")
    try:
        p = subprocess.run([str(TOOLS_DIR / "decode_video.exe"), str(RES / "received.264")], capture_output=True, text=True, timeout=60)
        a = subprocess.run([str(TOOLS_DIR / "decode_audio.exe"), str(RES / "audio_received.opus"), codec], capture_output=True, text=True, timeout=60)
        if p.returncode or a.returncode:
            raise RuntimeError(f"decoders: video{p.returncode} {p.stderr[-200:]} / audio{a.returncode}")
        video = [tuple(map(int, x.split(","))) for x in p.stdout.splitlines() if "," in x]
        beeps_list = [tuple(map(int, x.split(","))) for x in a.stdout.splitlines() if "," in x]
        tv = [tuple(map(int, x.split(","))) for x in (RES / "video_time.csv").read_text().splitlines()]
        ta = [tuple(map(int, x.split(","))) for x in (RES / "audio_time.csv").read_text().splitlines()]
        vol = wraps(video)
        frames_list = [((vol[i], n), tv[i][0]) for i, n in video if n in (15, 30, 45) and tv[i][0] > 0]
        sounds = [(b[0], ta[b[0]][0] + round(b[1] * 1000000 / 48000), b[2] if len(b) > 2 else 3) for b in beeps_list if ta[b[0]][0] > 0]
        r["server"] = {"frames": len(video), "beeps": len(beeps_list)}
        # cada quadro claro (depois do SR) com o bipe mais perto, dentro de 300 ms
        pairs = []
        for n, t in frames_list:
            b = min(sounds, key=lambda x: abs(x[1] - t)) if sounds else None
            if b and abs(b[1] - t) < 300000:
                pairs.append((n, t, b))
        if len(pairs) < 3:
            errors_list.append(f"few A/V events after the SR:{len(frames_list)} bright frames,{len(sounds)} beeps, {len(pairs)} pairs")
        else:
            # a camera falsa do Chrome anda 10,066 s por volta e o microfone 10,000 s: a defasagem
            # muda ~66 ms a cada volta ja na origem. O que conta e o que o caminho acrescenta:
            # defasagem no servidor menos a da origem, para o mesmo quadro claro.
            r["offsets_ms"] = [round((b[1] - t) / 1000, 1) for _, t, b in pairs]
            source = source_deviations(r.get("source"), [n for n, _, _ in pairs])
            r["source_ms"] = source and [None if x is None else round(x, 1) for x in source]
            if not source or None in source:
                errors_list.append(f"no source offset to compare against:{r.get('source_ms')}")
            else:
                r["added_ms"] = [round(a - b, 1) for a, b in zip(r["offsets_ms"], source)]
                if any(abs(d) > 40 for d in r["added_ms"]):
                    errors_list.append(f"the path changed the A/V offset by more than 40 ms: server{r['offsets_ms']}, origin {r['source_ms']}")
            if channels == 2:
                r["channels"] = [b[2] for _, _, b in pairs[-3:]]
                if r["channels"] != [1, 2, 3]:
                    errors_list.append(f"stereo: channels of the beeps{r['channels']} (expected left, right, both)")
    except (OSError, ValueError, IndexError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(str(e))
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, r


# ------------------------------------------------------------------ resolucao e taxa por direcao

def direcoes(role, browser):
    """The server sends 640x360 at 30 while Chrome sends the camera at 320x180 at 15."""
    item = ("H.264 640x360 a 30", "h264", "0", "marked_h264_640.264", 30, ("video/h264", None))
    errors_list, r = video_output(item, role, browser, extras=CAMERA, total=90, dims=(640, 360), with_camera=True)
    try:
        nums, dims = decode("h264", RES / "received.264")
        tv = [tuple(map(int, x.split(","))) for x in (RES / "video_time.csv").read_text().splitlines()]
        rate = (len(tv) - 1) * 90000 / ((tv[-1][1] - tv[0][1]) % (1 << 32)) if len(tv) > 1 else 0
        (r or {}).update({"server": {"frames": len(nums), "resolution": dims, "rate": round(rate, 2)}})
        if dims != "320x180" or len(nums) < 30 or contiguous(nums):
            errors_list.append(f"camera on the server:{len(nums)} frames {dims}, saltos {contiguous(nums)[:4]}")
        if not 15 * 0.75 <= rate <= 15 * 1.25:
            errors_list.append(f"camera on the server at{rate:.1f} frames/s, expected 15")
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(str(e))
    return errors_list, r


# ------------------------------------------------------------------ principal

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--only", choices=("video-output", "video-input", "audio", "directions"))
    ap.add_argument("--codec", help="only the combinations with this name (e.g. VP9, PCMA, 'H.264 Main')")
    ap.add_argument("--role", choices=("chrome", "server"))
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        print("signaling.exe missing; build the tools")
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    version, caps = capacidades(browser)
    print("browser:", version)
    roles = [args.role] if args.role else ["chrome", "server"]
    cases = []   # (grupo, nome, funcao, item, motivo_de_pulo)
    filter_ = (lambda n: args.codec.lower() in n.lower()) if args.codec else (lambda n: True)
    if args.only in (None, "video-output"):
        for it in VIDEO:
            skip_ = None if has(caps["vr"], *it[5]) else f"Chrome does not receive{it[0]}"
            cases.append(("video server->Chrome", it[0], video_output, it, skip_))
    if args.only in (None, "video-input"):
        for it in VIDEO:
            skip_ = None if has(caps["vs"], *it[5]) else f"Chrome does not send{it[0]}"
            cases.append(("video Chrome->server", it[0], video_input, it, skip_))
    if args.only in (None, "audio"):
        for it in AUDIO:
            skip_ = None if has(caps["ar"], it[3], None) else f"Chrome does not receive{it[0]}"
            cases.append(("audio server->Chrome", it[0], av_saida, it, skip_))
            skip_ = None if has(caps["as"], it[3], None) else f"Chrome does not send{it[0]}"
            cases.append(("audio Chrome->server", it[0], av_entrada, it, skip_))
    if args.only in (None, "directions"):
        cases.append(("directions", "640x360@30 to Chrome, 320x180@15 to the server", None, None, None))
    report = {"browser": version, "cases": []}
    failures = 0
    for group, name, fn, item, skip_ in cases:
        if not filter_(name):
            continue
        for role in roles:
            t0 = time.monotonic()
            if skip_:
                errors_list, r, situation = [], None, "SKIPPED"
            else:
                try:
                    errors_list, r = direcoes(role, browser) if fn is None else fn(item, role, browser)
                except (Failure, OSError, RuntimeError, TimeoutError, ValueError, subprocess.TimeoutExpired) as e:
                    errors_list, r = [f"{type(e).__name__}: {e}"], None
                situation = "FAILED" if errors_list else "OK"
                failures += bool(errors_list)
            summary = {k: (r or {}).get(k) for k in ("rate", "max_interval_ms", "offsets_ms", "first_lap_ms", "second_lap_ms", "repeated", "source_ms", "added_ms", "channels", "clock_info", "raw_offsets_ms", "zero_ms", "server", "chrome")}
            if r and r.get("stats"):
                summary["stats"] = r["stats"]
            line = {"group": group, "combination": name, "role": role, "status": situation,
                     "reason": skip_, "errors": errors_list, "seconds": round(time.monotonic() - t0, 1), **summary}
            report["cases"].append(line)
            extra = skip_ or "; ".join(errors_list) or json.dumps({k: v for k, v in summary.items() if v and k != "stats"}, ensure_ascii=False)
            print(f"{situation:7} {group:24} {name:28} {role:6} {extra}", flush=True)
    (RES / "matriz-46.json").write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    ok = sum(c["status"] == "OK" for c in report["cases"])
    skip = sum(c["status"] == "SKIPPED" for c in report["cases"])
    print(f"== {ok} ok, {failures} failed, {skip} skipped (of {len(report['cases'])})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
