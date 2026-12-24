#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Prepara os dados dos testes do WebRtc (etapas 7.1 e 7.2): os videos, audios e pacotes de
#  referencia nao ficam no repositorio, sao gerados aqui por demanda.
#
#  1. Verificacao, antes de qualquer coisa: Python, FFmpeg e ffprobe, codificadores, formatos
#     de saida e filtros usados pelos geradores, um empacotamento RTP de prova por formato,
#     bibliotecas da BoringSSL da plataforma e o navegador (achado e com as extensoes RTP que
#     a nossa pilha negocia na oferta dele). Falta de qualquer item, menos o navegador, para
#     tudo: nenhum dado e gerado e o executavel de testes reprova todos os casos com a mensagem.
#     Navegador ausente e aviso (casos Interop pulados, como antes); navegador sem as extensoes
#     reprova os casos Interop.
#  2. Geracao: cada gerador roda so se falta um arquivo dele, se o arquivo mudou (tamanho ou
#     SHA-256), se o script mudou ou se mudou a versao do FFmpeg.
#  3. test/data/generated/manifest.txt: versao do FFmpeg, situacao do navegador, resumo de cada
#     gerador e tamanho + SHA-256 de cada arquivo. O executavel de testes le esse arquivo no
#     comeco (wrtc_test_init) e chama este script se faltar algo. Se a verificacao falha, o
#     manifesto sai e o motivo fica em test/data/generated/failure.txt.
#
#  Trava em test/data/generated/.trava: dois processos (CTest em paralelo) nao geram juntos.
#  WSL with the repository under /mnt: the Windows Python does the work, even when WSL has its
#  own FFmpeg. The data folder and its manifest (which records the FFmpeg version) are shared
#  with Windows, and the distribution's FFmpeg may not pack AV1 over RTP (6.1.1 does not).
#
#  uso: python prepare_data.py [--verify] [--force] [--no-browser] [--platform windows|linux]
#  saida: 0 pronto, 1 verificacao ou geracao falhou

import argparse, hashlib, os, platform, shutil, socket, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))          # pasta WebRtc
DATA = os.path.join(ROOT, "test", "data")
GENERATED = os.path.join(DATA, "generated")
MANIFEST = os.path.join(GENERATED, "manifest.txt")
FAILURE = os.path.join(GENERATED, "failure.txt")
LOCK = os.path.join(GENERATED, ".trava")
INTEROP = os.path.join(ROOT, "test", "interop")
BSSL = os.path.join(ROOT, "third_party", "boringssl", "lib")
sys.path.insert(0, HERE)
import ffmpeg_media   # noqa: E402

MEDIA = "media/"
REF = "rtp_ref/"
# nome, comando (script + argumentos), scripts de que depende, arquivos que gera (relativos a data/)
GENERATORS = [
    ("samples", ["tools/generate_samples.py"], ["tools/generate_samples.py", "tools/ffmpeg_media.py"],
     [MEDIA + n for n in ("h264.264", "h265.265", "vp8.ivf", "vp9.ivf", "av1.ivf")]),
    ("video43", ["interop/generate_video43.py", "@media/marked_h264.264"], ["interop/generate_video43.py"],
     [MEDIA + "marked_h264.264"]),
    # 8.1: o video da sincronia A/V a 30 qps (a 15 qps um quadro passa do limite de +-40 ms)
    ("video45_30", ["interop/generate_video43.py", "@media/marked_h264_30.264", "--fps", "30", "--frames", "120"], ["interop/generate_video43.py"],
     [MEDIA + "marked_h264_30.264"]),
    ("camera44", ["interop/generate_camera44.py", "@media/camera44.y4m"], ["interop/generate_camera44.py", "interop/generate_video43.py"],
     [MEDIA + "camera44.y4m"]),
    ("audio45", ["interop/generate_audio45.py", "@media/beeps_opus.bin"], ["interop/generate_audio45.py"],
     [MEDIA + n for n in ("beeps_opus.bin", "beeps_opus.wav", "camera45.wav")]),
    ("matriz46", ["interop/generate_matrix46.py"], ["interop/generate_matrix46.py", "interop/generate_video43.py", "interop/generate_audio45.py"],
     [MEDIA + n for n in ("marked_vp8.ivf", "marked_vp9.ivf", "marked_av1.ivf", "marked_h265.265", "marked_h264_main.264",
                          "marked_h264_high.264", "marked_h264_640.264", "beeps_opus_stereo.bin", "beeps_pcmu.bin",
                          "beeps_pcma.bin", "camera46_stereo.wav")]),
    # depende do pivo de video das amostras: refeito sempre que elas forem
    ("rtp_ref", ["tools/generate_rtp_ref.py"], ["tools/generate_rtp_ref.py", "tools/ffmpeg_media.py", "interop/generate_audio45.py"],
     [REF + n for n in ("opus_pivot.ogg", "opus_pivot.bin", "pcmu_pivot.raw", "pcma_pivot.raw")] +
     [REF + f + e for f in ("h264", "h265", "vp8", "vp9", "av1", "opus", "pcmu", "pcma") for e in (".bin", ".sdp")]),
]
DEPENDS = {"rtp_ref": ["samples"]}

ENCODERS = ["libx264", "libx265", "libvpx", "libvpx-vp9", "libaom-av1", "libopus", "pcm_mulaw", "pcm_alaw"]
OUTPUT_FORMATS = ["h264", "hevc", "ivf", "ogg", "wav", "yuv4mpegpipe", "rtp", "mulaw", "alaw"]
FILTERS = ["testsrc2", "sine"]
# um quadro (ou um pouco de audio) de cada formato pelo muxer rtp: o FFmpeg desta maquina aceita o codec
RTP_PROOFS = [
    ("H.264", ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=30", "-frames:v", "1", "-c:v", "libx264"]),
    ("H.265", ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=30", "-frames:v", "1", "-c:v", "libx265", "-x265-params", "log-level=error"]),
    ("VP8", ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=30", "-frames:v", "1", "-c:v", "libvpx"]),
    ("VP9", ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=30", "-frames:v", "1", "-c:v", "libvpx-vp9"]),
    ("AV1", ["-f", "lavfi", "-i", "testsrc2=size=64x64:rate=30", "-frames:v", "1", "-c:v", "libaom-av1", "-cpu-used", "8"]),
    ("Opus", ["-f", "lavfi", "-i", "sine=sample_rate=48000:duration=0.1", "-c:a", "libopus"]),
    ("PCMU", ["-f", "lavfi", "-i", "sine=sample_rate=8000:duration=0.1", "-c:a", "pcm_mulaw"]),
    ("PCMA", ["-f", "lavfi", "-i", "sine=sample_rate=8000:duration=0.1", "-c:a", "pcm_alaw"]),
]
# extensoes de cabecalho RTP que a nossa pilha negocia (connection/) e os testes conferem
EXTENSIONS = [
    "urn:ietf:params:rtp-hdrext:sdes:mid",
    "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01",
    "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time",
    "urn:ietf:params:rtp-hdrext:ssrc-audio-level",
]


# ------------------------------------------------------------------ verificacao

class Item:
    def __init__(self, name, ok, detail, blocks, warning=False):
        self.name, self.ok, self.detail, self.blocks, self.warning = name, ok, detail, blocks, warning


def ffmpeg_list(ffmpeg, option):
    """Nomes da lista -encoders / -muxers / -filters (segunda coluna)."""
    p = subprocess.run([ffmpeg, "-hide_banner", option], capture_output=True, text=True, errors="replace")
    names = set()
    for line in p.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and not line.startswith(" ---") and "=" not in parts[0]:
            for n in parts[1].split(","):
                names.add(n)
    return names


def rtp_proof(ffmpeg, args):
    """Um empacotamento RTP de verdade para uma porta local: quantos pacotes chegaram, ou o erro."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0)); s.settimeout(0.5)
    port = s.getsockname()[1]
    p = subprocess.run([ffmpeg, "-hide_banner", "-v", "error", "-y", *args, "-strict", "experimental", "-f", "rtp",
                        "-rtpflags", "skip_rtcp", "rtp://127.0.0.1:%d?pkt_size=1200" % port], capture_output=True, text=True, errors="replace")
    n = 0
    try:
        while True:
            s.recv(65536); n += 1
    except socket.timeout:
        pass
    s.close()
    return n, p.stderr.strip()[-200:]


def verify_browser():
    import browser
    exe = browser.find_browser()
    if not exe:
        return Item("Browser", False, "no Chrome, Chromium or Edge (WEBRTC_BROWSER)", "Interop cases (come out skipped)", warning=True)
    js = ("(async () => { const pc = new RTCPeerConnection(); pc.addTransceiver('audio'); pc.addTransceiver('video');"
          " const o = await pc.createOffer(); pc.close(); return o.sdp; })()")
    try:
        with browser.Browser(exe) as nav:
            version = nav.version() or "?"
            sdp = nav.cdp.js(js) or ""
    except Exception as e:   # noqa: BLE001  (qualquer falha do navegador vira o motivo)
        return Item("Browser", False, "%s did not open: %s" % (exe, e), "Interop cases")
    offered = {l.split(None, 1)[1].strip() for l in sdp.splitlines() if l.startswith("a=extmap:") and " " in l}
    missing = [u for u in EXTENSIONS if u not in offered]
    v = version.split("Chrome/")[1].split()[0] if "Chrome/" in version else version
    if missing:
        return Item("Browser and RTP extensions", False, "%s %s without: %s" % (os.path.basename(exe), v, ", ".join(missing)), "Interop cases")
    return Item("Browser and RTP extensions", True, "%s %s with the %d extensions" % (os.path.basename(exe), v, len(EXTENSIONS)), "Interop cases")


def verify(platform_name, with_browser):
    items = []
    ok_py = sys.version_info >= (3, 8)
    items.append(Item("Python", ok_py, platform.python_version(), "data generation"))
    ffmpeg, ffprobe = ffmpeg_media.find()
    version = None
    if not ffmpeg:
        items.append(Item("FFmpeg e ffprobe", False, "not found (variable WRTC_FFMPEG = folder or executable, or PATH)", "data generation"))
    else:
        p = subprocess.run([ffmpeg, "-hide_banner", "-version"], capture_output=True, text=True, errors="replace")
        version = (p.stdout.split("\n")[0].split(" ")[2:3] or ["?"])[0]
        items.append(Item("FFmpeg e ffprobe", True, "%s (%s)" % (version, os.path.dirname(ffmpeg)), "data generation"))
        for title, option, required in (("Encoders", "-encoders", ENCODERS), ("Output formats", "-muxers", OUTPUT_FORMATS),
                                        ("Filters", "-filters", FILTERS)):
            has = ffmpeg_list(ffmpeg, option)
            missing = [x for x in required if x not in has]
            items.append(Item(title, not missing, "missing: " + ", ".join(missing) if missing else ", ".join(required), "data generation"))
        bad_ones = []
        for name, args in RTP_PROOFS:
            n, error = rtp_proof(ffmpeg, args)
            if n == 0:
                bad_ones.append("%s (%s)" % (name, error or "no packet"))
        items.append(Item("FFmpeg RTP packetization", not bad_ones, "did not packetize:" + "; ".join(bad_ones) if bad_ones else
                          ", ".join(n for n, _ in RTP_PROOFS), "reference packets"))
    if platform_name == "windows":
        libs = [os.path.join(BSSL, "win-x64", c, n) for c in ("Release", "Debug") for n in ("crypto.lib", "ssl.lib")]
        redo = "third_party/boringssl/build_windows.bat"
    else:
        libs = [os.path.join(BSSL, a, n) for a in ("linux-x64", "linux-arm64") for n in ("libcrypto.a", "libssl.a")]
        redo = "third_party/boringssl/build_linux.sh"
    missing = [os.path.relpath(l, BSSL) for l in libs if not os.path.isfile(l)]
    items.append(Item("BoringSSL (%s)" % platform_name, not missing, ("missing %s: run %s" % (", ".join(missing), redo)) if missing else
                      "%d libraries" % len(libs), "WebRtc build"))
    if with_browser:
        items.append(verify_browser())
    else:
        items.append(Item("Browser", False, "not checked on this platform", "Interop cases (come out skipped)", warning=True))
    return items, ffmpeg, version


def show(items):
    for i in items:
        sit = "ok   " if i.ok else ("warn " if i.warning else "MISSING")
        print("  %-5s %-28s %s%s" % (sit, i.name, i.detail, "" if i.ok else "  -> blocks: " + i.blocks))


# ------------------------------------------------------------------ manifesto e geracao

def file_sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def scripts_sha(scripts):
    h = hashlib.sha256()
    for s in scripts:
        h.update(s.encode()); h.update(open(os.path.join(ROOT, "test", s), "rb").read())
    return h.hexdigest()[:16]


def read_manifest():
    m = {"stage": {}, "file": {}, "ffmpeg": None, "browser": {}}
    try:
        for line in open(MANIFEST, encoding="utf-8"):
            p = line.split()
            if len(p) >= 2 and p[0] == "ffmpeg": m["ffmpeg"] = p[1]
            elif len(p) == 3 and p[0] == "stage": m["stage"][p[1]] = p[2]
            elif len(p) == 4 and p[0] == "file": m["file"][p[1]] = (int(p[2]), p[3])
            elif p and p[0].startswith("browser-"): m["browser"][p[0]] = line.rstrip()
    except OSError:
        pass
    return m


def needs(name, scripts, outputs, old, version, redone, force):
    """Motivo para rodar o gerador de novo, ou None."""
    if force: return "request (--force)"
    if old["ffmpeg"] != version: return "FFmpeg diferente (%s -> %s)" % (old["ffmpeg"], version)
    if old["stage"].get(name) != scripts_sha(scripts): return "script changed"
    for d in DEPENDS.get(name, []):
        if d in redone: return "%s was redone" % d
    for s in outputs:
        c = os.path.join(DATA, s)
        if not os.path.isfile(c): return "falta %s" % s
        size, sha = old["file"].get(s, (None, None))
        if os.path.getsize(c) != size or file_sha(c) != sha: return "%s changed" % s
    return None


def generate(ffmpeg, version, browser_line, force):
    old = read_manifest()
    env = dict(os.environ)
    env["PATH"] = os.path.dirname(ffmpeg) + os.pathsep + env.get("PATH", "")    # os geradores chamam "ffmpeg"
    env["WRTC_FFMPEG"] = os.path.dirname(ffmpeg)
    redone = []
    for name, command_line, scripts, outputs in GENERATORS:
        reason = needs(name, scripts, outputs, old, version, redone, force)
        if not reason:
            continue
        args = [os.path.join(DATA, a[1:]) if a.startswith("@") else a for a in command_line[1:]]
        script = os.path.join(ROOT, "test", command_line[0])
        t0 = time.time()
        p = subprocess.run([sys.executable, script, *args], cwd=os.path.dirname(script), env=env,
                           capture_output=True, text=True, errors="replace")
        missing = [s for s in outputs if not os.path.isfile(os.path.join(DATA, s))]
        if p.returncode != 0 or missing:
            raise RuntimeError("generator %s (%s) exited with %d%s:\n%s" % (name, reason, p.returncode,
                               ", missing" + ", ".join(missing) if missing else "", (p.stdout + p.stderr).strip()[-1500:]))
        redone.append(name)
        print("  generated %-9s %5.1f s  (%s)" % (name, time.time() - t0, reason))
    lines = ["# test/data/generated/manifest.txt: made by test/tools/prepare_data.py; do not edit",
              "version 1", "ffmpeg %s" % version, browser_line]
    # a pasta de dados e a mesma no Windows e no WSL (/mnt): a situacao do navegador e por
    # plataforma, e a da outra fica como estava (uma rodada no Linux nao pula os Interop do Windows)
    own = browser_line.split()[0]
    lines += [l for k, l in sorted(old["browser"].items()) if k != own]
    for name, command_line, scripts, outputs in GENERATORS:
        lines.append("stage %s %s" % (name, scripts_sha(scripts)))
    total = 0
    for name, command_line, scripts, outputs in GENERATORS:
        for s in outputs:
            c = os.path.join(DATA, s)
            total += os.path.getsize(c)
            lines.append("file %s %d %s" % (s, os.path.getsize(c), file_sha(c)))
    tmp = MANIFEST + ".new_"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp, MANIFEST)
    return redone, total


class Lock:
    def __enter__(self):
        end = time.time() + 600
        while True:
            try:
                self.fd = os.open(LOCK, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
                os.write(self.fd, str(os.getpid()).encode())
                return self
            except FileExistsError:
                try:
                    if time.time() - os.path.getmtime(LOCK) > 900:     # resto de um processo que morreu
                        os.remove(LOCK); continue
                except OSError:
                    continue
                if time.time() > end:
                    raise RuntimeError("lock %s held for more than 10 min" % LOCK)
                time.sleep(0.5)

    def __exit__(self, *a):
        os.close(self.fd)
        try: os.remove(LOCK)
        except OSError: pass
        return False


# ------------------------------------------------------------------ WSL

def windows_python_from_wsl():
    if not sys.platform.startswith("linux") or "microsoft" not in platform.release().lower():
        return None
    if not HERE.startswith("/mnt/") and ffmpeg_media.find()[0]:
        return None
    return shutil.which("python.exe") or shutil.which("py.exe")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--verify", action="store_true", help="only checks, does not generate")
    ap.add_argument("--force", action="store_true", help="generates everything again")
    ap.add_argument("--no-browser", action="store_true", help="does not open the browser")
    ap.add_argument("--platform", dest="platform_name", choices=("windows", "linux"), default="windows" if os.name == "nt" else "linux")
    a = ap.parse_args()

    py_win = windows_python_from_wsl()
    if py_win:
        # mesma pasta de dados pelo /mnt: o Python e o FFmpeg do Windows fazem o trabalho
        path = subprocess.run(["wslpath", "-w", os.path.abspath(__file__)], capture_output=True, text=True).stdout.strip()
        args = [py_win, path, "--platform", "linux", "--no-browser"] + (["--verify"] if a.verify else []) + (["--force"] if a.force else [])
        print("prepare_data: WSL, handing over to Windows (%s)" % py_win)
        return subprocess.run(args).returncode

    os.makedirs(GENERATED, exist_ok=True)
    print("prepare_data: check (%s)" % a.platform_name)
    items, ffmpeg, version = verify(a.platform_name, not a.no_browser and (a.platform_name == "windows" or os.name != "nt"))
    show(items)
    bad_ones = [i for i in items if not i.ok and not i.warning and not i.name.startswith("Browser")]
    nav = next(i for i in items if i.name.startswith("Browser"))
    browser_line = "browser-%s %s %s" % (a.platform_name, "ok" if nav.ok else ("warning" if nav.warning else "fail"), nav.detail)
    if bad_ones:
        reason = "; ".join("%s: %s" % (i.name, i.detail) for i in bad_ones)
        with open(FAILURE, "w", encoding="utf-8") as f:
            f.write("check of the test environment failed (test/tools/prepare_data.py): %s\n" % reason)
        try: os.remove(MANIFEST)
        except OSError: pass
        print("prepare_data: FAILED -" + reason)
        return 1
    if a.verify:
        print("prepare_data: check ok")
        return 0
    try:
        with Lock():
            t0 = time.time()
            redone, total = generate(ffmpeg, version, browser_line, a.force)
    except Exception as e:   # noqa: BLE001
        with open(FAILURE, "w", encoding="utf-8") as f:
            f.write("generation of the test data failed (test/tools/prepare_data.py): %s\n" % e)
        try: os.remove(MANIFEST)
        except OSError: pass
        print("prepare_data: FAILED - %s" % e)
        return 1
    try: os.remove(FAILURE)
    except OSError: pass
    print("prepare_data: done, %s, %.1f MB in test/data (%.1f s)" %
          ("redone: " + ", ".join(redone) if redone else "nothing to generate", total / 1e6, time.time() - t0))
    return 0


if __name__ == "__main__":
    sys.exit(main())
