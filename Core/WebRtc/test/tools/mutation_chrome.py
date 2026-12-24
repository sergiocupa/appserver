#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Pendencia 4.10 (A8): prova por mutacao das etapas com o Chrome (4.1 a 4.10), no Windows. Para cada
#  etapa, um defeito plausivel na biblioteca: aplica, recompila o WebRtc.lib (Release) e as
#  ferramentas (build_tools.bat), roda o script de interop da etapa -- que tem de reprovar --
#  e volta o fonte byte a byte (tambem se for interrompido). Antes, cada script roda sem mutacao e
#  tem de passar. Cada passo imprime a hora; build e script tem limite de tempo.
#
#  Pesado: o Chrome e os codificadores ocupam a maquina por ~1 h (a matriz da 4.6 sozinha leva ~10
#  min, e a 4.10 roda com WEBRTC_LONG_MINUTES=3). Rodar com a maquina livre.
#  uso: python -u mutation_chrome.py [--stage 4.3] [--no-baseline]

import argparse, os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
WR = os.path.abspath(os.path.join(HERE, "..", ".."))
ROOT = os.path.dirname(os.path.dirname(WR))
MSBUILD = r"C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe"
BUILD_LIMIT = 900

# (etapa, descricao, arquivo relativo a Core/WebRtc/, trecho original, trecho mutado, script, argumentos, limite em s)
MUTATIONS = [
    ("4.1", "candidate written with 'tip' instead of 'typ'", "sdp/wrtc_sdp.c",
     '"candidate:%s %u %s %u %s %u typ %s"', '"candidate:%s %u %s %u %s %u tip %s"', "signaling.py", "", 600),
    # (16/11: sumir com o aviso de abertura escapava -- a ponta ecoa pelos eventos de mensagem)
    ("4.2", "received message delivered without the last byte", "datachannel/wrtc_datachannel.c",
     "                e->n = empty ? 0 : s.n;",
     "                e->n = empty ? 0 : (s.n > 1 ? s.n - 1 : s.n);", "transport.py", "--idle-ms 125000", 900),
    ("4.3", "STAP-A with the wrong NAL size (server -> Chrome)", "media/formats/wrtc_fmt_nal.c",
     # (16/11: o FU-A sem o bit de fim escapava -- os quadros de 320x180 cabem num pacote, nao ha FU)
     "                c[o++] = (uint8_t)un->n;",
     "                c[o++] = (uint8_t)(un->n + 1);", "video.py", "", 600),
    ("4.4", "end of FU-A ignored on receive (Chrome -> server)", "media/formats/wrtc_fmt_nal.c",
     "int s = fu >> 7, e = (fu >> 6) & 1,", "int s = fu >> 7, e = 0,", "camera.py", "", 600),
    ("4.11", "TWCC feedback not sent to Chrome", "connection/wrtc_connection.c",
     "if (wrtc_twcc_receiver_rtcp(c->twcc, now, &w, 0) > 0) send_rtcp(c, &w);",
     "(void)w;", "camera.py", "", 600),
    # (16/11: o NTP adiantado nas DUAS trilhas escapava -- a sincronia e relativa; so o audio agora)
    ("4.5", "audio SR with the NTP clock 250 ms ahead", "media/wrtc_sender.c",
     "wrtc_rtcp_put_sr(w, e->c.ssrc, wrtc_sender_ntp(e, now_us),",
     "wrtc_rtcp_put_sr(w, e->c.ssrc, wrtc_sender_ntp(e, now_us) + (e->c.clock_rate == 48000 ? (1ull << 30) : 0),", "av.py", "", 900),
    ("4.6", "VP8: S bit (start of partition) never set", "media/formats/wrtc_fmt_vpx.c",
     'c[o++] = (uint8_t)(0x80 | (first ? 0x10 : 0));     /* X, S no primeiro, PID 0 */',
     'c[o++] = (uint8_t)0x80; (void)first;               /* X, S no primeiro, PID 0 */', "matrix.py", "--only video-output --codec VP8", 900),   # so o VP8 (o audio da matriz oscila: 8.1)
    ("4.7", "channel text sent as binary", "datachannel/wrtc_datachannel.c",
     "uint32_t ppid = binary ? (n ? PPID_BINARY : PPID_BINARY_EMPTY) : (n ? PPID_TEXT : PPID_TEXT_EMPTY);",
     "uint32_t ppid = !binary ? (n ? PPID_BINARY : PPID_BINARY_EMPTY) : (n ? PPID_TEXT : PPID_TEXT_EMPTY);", "goal47.py", "", 900),
    # (16/11: ignorar o NACK do Chrome escapava -- o pedido de quadro-chave logo depois recupera o video)
    # (e entregar quadro dependente ao decoder tambem escapava: o NACK recupera antes de quebrar)
    ("4.8", "control rate stuck at the maximum (does not adapt)", "media/congestion/wrtc_rate_control.c",
     "    c->rate = limita(c, t);", "    c->rate = c->c.rate_max; (void)t;", "network48.py", "", 1500),
    ("4.9", "ICE restart without new credentials in the SDP", "connection/wrtc_connection.c",
     "    if (r == WRTC_OK) r = wrtc_neg_restart_ice(&c->neg, wrtc_ice_ufrag(c->ice), wrtc_ice_pwd(c->ice));\n    if (r == WRTC_OK) { c->ice_remote = 0;",
     "    if (r == WRTC_OK) { c->ice_remote = 0;", "restart49.py", "", 1200),
    # (16/11: a deriva nas DUAS trilhas escapava -- a sincronia e relativa; so o audio agora)
    ("4.10", "audio SR clock runs 0.05% faster (drift)", "media/wrtc_sender.c",
     "uint64_t wrtc_sender_ntp(const WrtcSender* e, uint64_t now_us) { return e->ntp_zero + wrtc_us_to_ntp((int64_t)now_us); }",
     "uint64_t wrtc_sender_ntp(const WrtcSender* e, uint64_t now_us) { return e->ntp_zero + wrtc_us_to_ntp((int64_t)(now_us + (e->c.clock_rate == 48000 ? now_us / 2000 : 0))); }",
     "long410.py", "--minutes 12", 1500),   # 12 min: a deriva compara 5 min iniciais e finais (com 3 min as janelas se sobrepoem e ela escapava)
]


def hour():
    return time.strftime("%H:%M:%S")


def log(m):
    # o motivo vem do log do Chrome e pode ter caractere fora do cp1252 do console (16/11: a rodada caiu)
    if hasattr(sys.stdout, "reconfigure"): sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    print("[%s] %s" % (hour(), m), flush=True)


def run_(cmd, limit, output=None, env=None):
    try:
        with open(output or os.devnull, "w", encoding="utf-8", errors="replace") as f:
            return subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, timeout=limit, env=env, shell=isinstance(cmd, str)).returncode
    except subprocess.TimeoutExpired:
        return 124


def compile_tool():
    lg = os.path.join(os.environ.get("TEMP", "."), "mutacao_chrome_build.log")
    if run_([MSBUILD, os.path.join(WR, "WebRtc.vcxproj"), "-p:Configuration=Release", "-p:Platform=x64",
             "-p:SolutionDir=" + ROOT + "\\", "-m", "-v:m", "-nologo"], BUILD_LIMIT, lg) != 0:
        return False
    return run_('"%s"' % os.path.join(HERE, "build_tools.bat"), BUILD_LIMIT, lg + ".tools") == 0


def script(name, args, limit):
    env = dict(os.environ, WEBRTC_LONG_MINUTES="3")
    lg = os.path.join(os.environ.get("TEMP", "."), "mutacao_chrome_%s.log" % name)
    cmd = 'python "%s" %s' % (os.path.join(WR, "test", "interop", name), args)
    if name in ("signaling.py", "transport.py", "video.py", "camera.py", "av.py"):   # como no test_interop.c
        cmd += ' --output "%s"' % os.path.join(WR, "test", "interop", "results")
    t0 = time.monotonic()
    rc = run_(cmd, limit, lg, env)
    return rc, time.monotonic() - t0, reason(lg)


def reason(lg):
    """A primeira linha FALHA do log do script (o motivo da reprovacao), curta."""
    try:
        for line in open(lg, encoding="utf-8", errors="replace"):
            if line.startswith("FAIL"):
                return line.strip()[:160]
    except OSError:
        pass
    return ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage")
    ap.add_argument("--no-baseline", action="store_true", help="does not run the scripts without mutation first")
    a = ap.parse_args()
    steps = set(a.stage.split(",")) if a.stage else None          # --stage 4.3,4.7
    items_list = [m for m in MUTATIONS if (not steps or m[0] in steps) and m[3] is not None]
    no_baseline = []                                                   # etapas cuja base nao passa
    log("building WebRtc and the tools without mutation")
    if not compile_tool():
        log("build without mutation failed"); return 1
    if not a.no_baseline:
        for (stage, _, _, _, _, name, args, limit) in items_list:
            # a base pode ter falha intermitente (16/11: a sequencia visivel do video.py, secao 8 do
            # docs/pendencias.html); ate 3 tentativas -- e a mutacao mostra o motivo, para separar
            for attempt in range(1, 4):
                log("without mutation: %s %s (attempt %d)" % (stage, name, attempt))
                rc, dur, by_ = script(name, args, limit)
                log("  %s (code %d, %.0f s) %s" % ("ok" if rc == 0 else "FAILED", rc, dur, by_))
                if rc in (0, 77): break
            if rc == 77: log("no browser: nothing to prove"); return 77
            if rc != 0:
                # base que nao passa: a mutacao nao provaria nada; a etapa fica de fora e e contada
                no_baseline.append("%s (%s)" % (stage, by_ or "code %d" % rc))
        items_list = [m for m in items_list if not any(x.startswith(m[0] + " ") for x in no_baseline)]
    caught, escaped, invalid_ones = 0, [], []
    for k, (stage, desc, arq, de_, to_, name, args, limit) in enumerate(items_list, 1):
        path = os.path.join(WR, arq)
        original = open(path, "rb").read()
        text_ = original.decode("utf-8"); crlf = "\r\n" in text_; t = text_.replace("\r\n", "\n")
        if t.count(de_) != 1:
            invalid_ones.append("%s %s: snippet appears %d times" % (stage, desc, t.count(de_))); continue
        log("%d/%d %s %s: compilando" % (k, len(items_list), stage, desc))
        try:
            new_one = t.replace(de_, to_)
            open(path, "wb").write((new_one.replace("\n", "\r\n") if crlf else new_one).encode("utf-8"))
            if not compile_tool():
                invalid_ones.append("%s %s: does not build" % (stage, desc)); continue
            log("  rodando %s %s" % (name, args))
            rc, dur, by_ = script(name, args, limit)
        finally:
            open(path, "wb").write(original)
            assert open(path, "rb").read() == original, "source did not come back:" + path
        if rc not in (0, 77):
            caught += 1; log("  caught   %s %s (code %d, %.0f s) %s" % (stage, desc, rc, dur, by_))
        else:
            escaped.append("%s %s" % (stage, desc)); log("  ESCAPED  %s %s (code %d, %.0f s)" % (stage, desc, rc, dur))
    log("building the right source again")
    compile_tool()
    for i in invalid_ones: log("INVALIDA " + i)
    for x in no_baseline: log("NO BASELINE (not proven)" + x)
    log("mutations: %d of %d caught%s" % (caught, len(items_list), (", escaparam: " + "; ".join(escaped)) if escaped else ""))
    return 0 if caught == len(items_list) and not invalid_ones and not no_baseline else 1


if __name__ == "__main__":
    sys.exit(main())
