#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Captura ofertas e respostas SDP reais do navegador para os testes do SDP (etapa 2.1).
#  Grava em Core/WebRtc/test/data/sdp/<navegador><versao>_<caso>.sdp, byte a byte (CRLF).
#
#  uso: python capture_sdp.py [--browser <exe>]

import argparse, os, re, sys
from browser import Browser, Failure, HERE

DESTINATION = os.path.join(HERE, "..", "data", "sdp")

JS = r"""
(async () => {
  const wait_collect = (pc) => new Promise(ok => {
    if (pc.iceGatheringState === 'complete') return ok();
    pc.addEventListener('icegatheringstatechange', () => { if (pc.iceGatheringState === 'complete') ok(); });
    setTimeout(ok, 5000);
  });
  const r = {};
  // 1. oferta com audio, video e DataChannel (sem candidatos: trickle)
  let a = new RTCPeerConnection();
  a.addTransceiver('audio'); a.addTransceiver('video'); a.createDataChannel('data');
  let o = await a.createOffer();
  r.offer_av_dc = o.sdp;
  // 2. a mesma oferta depois da coleta completa (com candidatos no SDP)
  await a.setLocalDescription(o);
  await wait_collect(a);
  r.offer_av_dc_candidates = a.localDescription.sdp;
  // 3. resposta do navegador a essa oferta
  let b = new RTCPeerConnection();
  await b.setRemoteDescription(a.localDescription);
  let resp = await b.createAnswer();
  r.answer_av_dc = resp.sdp;
  // 4. oferta so com DataChannel
  let c = new RTCPeerConnection();
  c.createDataChannel('so-data');
  r.offer_dc_only = (await c.createOffer()).sdp;
  // 5. oferta so para receber video (como um visualizador)
  let d = new RTCPeerConnection();
  d.addTransceiver('video', { direction: 'recvonly' });
  r.offer_receives_video = (await d.createOffer()).sdp;
  [a, b, c, d].forEach(p => p.close());
  return r;
})()
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser", default=None)
    a = ap.parse_args()
    with Browser(a.browser) as nav:
        if not nav.cdp:
            print("capture_sdp: no browser found"); return 77
        ua = nav.version()
        m = re.search(r"(Chrome|Edg|Chromium)/(\d+)", ua or "")
        prefix = (("edge" if m.group(1) == "Edg" else m.group(1).lower()) + m.group(2)) if m else "browser"
        res = nav.cdp.js(JS)
    os.makedirs(DESTINATION, exist_ok=True)
    for name, sdp in sorted(res.items()):
        path = os.path.join(DESTINATION, "%s_%s.sdp" % (prefix, name))
        with open(path, "wb") as f:
            f.write(sdp.encode("utf-8"))
        print("%-60s %5d bytes, %3d lines" % (os.path.relpath(path, os.path.join(HERE, "..")), len(sdp), sdp.count("\n")))
    print("browser:", ua)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Failure as e:
        print("capture_sdp: failed:", e); sys.exit(1)
