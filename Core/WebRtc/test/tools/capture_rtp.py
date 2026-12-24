#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Captura de RTP/RTCP reais do Chrome para os testes da etapa 2.7, usando a nossa pilha como a
#  outra ponta (capture_rtp.exe: ICE, DTLS-SRTP e SRTP nossos). Tambem e o primeiro contato da
#  pilha com o Chrome de verdade.
#
#  O Chrome manda video de um canvas e audio de um oscilador (nao precisa de camera nem de
#  permissao) e recebe o video sintetico da nossa ponta (que provoca NACK, PLI e TWCC). Tudo em
#  loopback (--allow-loopback-in-peer-connection).
#
#  Grava Core/WebRtc/test/data/rtp/<navegador><versao>_capture.bin (registros 'R'/'C' + tamanho +
#  bytes em claro) e <...>_offer.sdp / _answer.sdp, e mostra o resumo e as estatisticas do
#  Chrome (getStats).
#
#  Com --codec (VP8, VP9, H264, H265, AV1; etapa 2.8) a resposta deixa so esse codec de video e
#  o prefixo vira <navegador><versao>_<codec>. Depois da captura, o depacketize.exe monta o video
#  com a nossa camada media/ e o FFmpeg confere se decodifica (WRTC_FFMPEG ou PATH).
#
#  Com --twcc (etapa 2.10) a nossa ponta manda o feedback TWCC do que recebe, e o script mostra a
#  estimativa de banda do Chrome (availableOutgoingBitrate) e a taxa do video dele a cada segundo.
#  Nao grava fixtura: e uma medida. --measure faz a mesma medida sem o feedback, para comparar.
#
#  uso: python capture_rtp.py [--browser <exe>] [--seconds 8] [--codec VP8] [--twcc]

import argparse, json, os, re, shutil, subprocess, sys, tempfile, time
from browser import Browser, Failure, HERE, ROOT
import ffmpeg_media

EXE = os.path.join(ROOT, "x64", "Release", "tools", "capture_rtp.exe")
DEPACKETIZE_TOOL = os.path.join(ROOT, "x64", "Release", "tools", "depacketize.exe")
EXTENSION = {"VP8": ".ivf", "VP9": ".ivf", "AV1": ".ivf", "H264": ".h264", "H265": ".h265"}
DESTINATION = os.path.join(HERE, "..", "data", "rtp")

JS_OFFER = r"""
(async () => {
  const cv = document.createElement('canvas'); cv.width = 320; cv.height = 240; document.body.appendChild(cv);
  const g = cv.getContext('2d'); let k = 0;
  window._drawing = setInterval(() => {
    g.fillStyle = 'hsl(' + ((k * 7) % 360) + ',80%,50%)'; g.fillRect(0, 0, 320, 240);
    g.fillStyle = '#fff'; g.font = '48px sans-serif'; g.fillText(String(k++), 20, 130);
  }, 33);
  const video = cv.captureStream(30);
  const ac = new AudioContext(); const osc = ac.createOscillator(); osc.frequency.value = 440;
  const dst = ac.createMediaStreamDestination(); osc.connect(dst); osc.start();
  const flow = new MediaStream([...video.getVideoTracks(), ...dst.stream.getAudioTracks()]);
  const pc = new RTCPeerConnection(); window.pc = pc;
  flow.getTracks().forEach(t => pc.addTrack(t, flow));
  pc.ontrack = e => {
    const v = document.createElement('video'); v.muted = true; v.autoplay = true;
    v.srcObject = new MediaStream([e.track]); document.body.appendChild(v); v.play().catch(() => {});
  };
  await pc.setLocalDescription(await pc.createOffer());
  await new Promise(ok => {
    if (pc.iceGatheringState === 'complete') return ok();
    pc.addEventListener('icegatheringstatechange', () => { if (pc.iceGatheringState === 'complete') ok(); });
    setTimeout(ok, 5000);
  });
  return pc.localDescription.sdp;
})()
"""

JS_BANDWIDTH = r"""
(async () => {
  let estimate = 0, bytes = 0, t = 0;
  (await pc.getStats()).forEach(s => {
    if (s.type === 'candidate-pair' && s.nominated && s.availableOutgoingBitrate) estimate = Math.round(s.availableOutgoingBitrate / 1000);
    if (s.type === 'outbound-rtp' && s.kind === 'video') { bytes = s.bytesSent; t = s.timestamp; }
  });
  const video = window._last && t > window._last.t ? Math.round((bytes - window._last.bytes) * 8 / (t - window._last.t)) : 0;
  window._last = { bytes, t };
  return JSON.stringify({ estimate, video });
})()
"""

JS_STATS = r"""
(async () => {
  const r = { connection: pc.connectionState, ice: pc.iceConnectionState, input: [], output: [], transport: null };
  (await pc.getStats()).forEach(s => {
    if (s.type === 'inbound-rtp') r.input.push({ type: s.kind, ssrc: s.ssrc, packets: s.packetsReceived, lost: s.packetsLost,
      nack: s.nackCount, pli: s.pliCount, fir: s.firCount, frames: s.framesDecoded });
    if (s.type === 'outbound-rtp') r.output.push({ type: s.kind, ssrc: s.ssrc, packets: s.packetsSent, nack: s.nackCount, pli: s.pliCount });
    if (s.type === 'transport') r.transport = { dtls: s.dtlsState, srtp: s.srtpCipher, tls: s.tlsVersion, cipher: s.dtlsCipher, role: s.dtlsRole };
  });
  return JSON.stringify(r);
})()
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser", default=None)
    ap.add_argument("--seconds", type=int, default=8)
    ap.add_argument("--codec", default=None, type=str.upper, choices=sorted(EXTENSION))
    ap.add_argument("--twcc", action="store_true", help="our side answers with TWCC feedback")
    ap.add_argument("--measure", action="store_true", help="only measures Chrome's bandwidth (no fixture written); --twcc already measures")
    a = ap.parse_args()
    if not os.path.exists(EXE):
        print("capture_rtp: build first (test/tools/build_tools.bat)"); return 1
    tmp = tempfile.mkdtemp(prefix="webrtc-capture-")
    offer, response_, output = (os.path.join(tmp, n) for n in ("offer.sdp", "reply.sdp", "capture.bin"))
    with Browser(a.browser, extras=["--allow-loopback-in-peer-connection"]) as nav:
        if not nav.cdp:
            print("capture_rtp: no browser found"); return 77
        ua = nav.version()
        m = re.search(r"(Chrome|Edg|Chromium)/(\d+)", ua or "")
        prefix = (("edge" if m.group(1) == "Edg" else m.group(1).lower()) + m.group(2)) if m else "browser"
        if a.codec:
            prefix += "_" + a.codec.lower()
        sdp = nav.cdp.js(JS_OFFER)
        with open(offer, "w", newline="") as f:
            f.write(sdp)
        print("offer: %d bytes; candidates: %s" % (len(sdp), re.findall(r"a=candidate:\S+ \d \S+ \d+ (\S+) (\d+) typ (\w+)", sdp)))
        proc = subprocess.Popen([EXE, offer, response_, output, str(a.seconds), a.codec or "-"] + (["twcc"] if a.twcc else []),
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        end = time.time() + 10
        while time.time() < end and not os.path.exists(response_) and proc.poll() is None:
            time.sleep(0.05)
        if not os.path.exists(response_):
            proc.kill(); print(proc.stdout.read()); print("capture_rtp: the tool did not write the answer"); return 1
        time.sleep(0.1)
        with open(response_, newline="") as f:
            text_ = f.read()
        r = nav.cdp.js("pc.setRemoteDescription({type: 'answer', sdp: %s}).then(() => 'ok', e => 'error: ' + e)" % json.dumps(text_))
        print("setRemoteDescription:", r)
        if r != "ok":
            proc.kill(); print(proc.stdout.read()); return 1
        if a.twcc or a.measure:
            series = []
            for _ in range(max(2, a.seconds - 2)):
                time.sleep(1)
                series.append(json.loads(nav.cdp.js(JS_BANDWIDTH)))
            print("Chrome bandwidth each second (estimate kbps / video sent kbps):",
                  " ".join("%s/%s" % (x["estimate"], x["video"]) for x in series))
        else:
            time.sleep(max(2, a.seconds - 2))         # fecha 2 s antes do fim da captura, para gravar o BYE
        print("Chrome statistics:", nav.cdp.js(JS_STATS))
        nav.cdp.js("pc.close(), 'closed'")
        try:
            out, _ = proc.communicate(timeout=a.seconds + 30)
        except subprocess.TimeoutExpired:
            proc.kill(); out, _ = proc.communicate()
        print(out)
        if proc.returncode != 0:
            print("capture_rtp: the tool exited with %d" % proc.returncode); return 1
    if a.twcc or a.measure:
        shutil.rmtree(tmp, ignore_errors=True)
        return 0
    os.makedirs(DESTINATION, exist_ok=True)
    for orig, name in ((output, "_capture.bin"), (offer, "_offer.sdp"), (response_, "_answer.sdp")):
        shutil.copyfile(orig, os.path.join(DESTINATION, prefix + name))
    print("written to", os.path.abspath(DESTINATION), "with the prefix", prefix)
    rc = check_video(a.codec, os.path.join(DESTINATION, prefix), tmp) if a.codec else 0
    shutil.rmtree(tmp, ignore_errors=True)
    return rc


def check_video(codec, prefix, tmp):
    """Monta o video da captura com a nossa camada media/ e confere com o FFmpeg."""
    if not os.path.exists(DEPACKETIZE_TOOL):
        print("depacketize: build first (test/tools/build_tools.bat)"); return 1
    video = os.path.join(tmp, "video" + EXTENSION[codec])
    p = subprocess.run([DEPACKETIZE_TOOL, prefix + "_capture.bin", prefix + "_answer.sdp", video], capture_output=True, text=True)
    print("depacketize:", (p.stdout + p.stderr).strip())
    if p.returncode != 0:
        return 1
    c = ffmpeg_media.check(video)
    print("ffmpeg: %s %sx%s, %d frames decoded%s" % (c["codec"], c["width"], c["height"], c["frames"],
                                                          ", no errors" if not c["errors"] else "; ERRORS:\n" + c["errors"]))
    m = re.search(r"(\d+) frames", p.stdout)
    mounted = int(m.group(1)) if m else -1
    if c["frames"] != mounted:
        print("ffmpeg decoded %d frames, media/ assembled %d" % (c["frames"], mounted))
    return 0 if c["frames"] > 0 and c["frames"] == mounted and not c["errors"] else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Failure as e:
        print("capture_rtp: failure:", e); sys.exit(1)
