#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.8: metadados e legendas de um video da biblioteca pelo DataChannel, no quadro certo.
#  O video marcado da 8.3 (640x360, 30 qps, 240 quadros = 8 s, numero em 12 bits) ganha, ao lado,
#  um objetos.txt (uma caixa por quadro, rotulo "q<numero>", posicao que depende do numero) e um
#  legendas.vtt ("A" de 1 a 2 s = quadros 30 a 59, "B" de 5 a 6 s = 150 a 179). O servidor manda cada
#  item pelo canal com o timestamp RTP do quadro dele (Core/appserver/src/realtime_video/routes/realtime_controller, 8.8). Para cada quadro que
#  o Chrome apresenta (requestVideoFrameCallback: rtpTimestamp), a pagina le o numero desenhado e
#  confere:
#   - a caixa daquele timestamp e a do mesmo quadro (rotulo e posicao): desvio 0 em todos;
#   - a legenda ativa naquele timestamp (de ts ate fim_ts) e a esperada para o numero: "A", "B" ou
#     nenhuma, sem erro em nenhum quadro; A e B aparecem;
#   - a volta ao comeco do arquivo (epoca 2) continua certa;
#   - o servidor leu os itens sem linha ruim e mandou sem falha.
#  Modos: arquivo (8.3, sem recodificar) e vivo (8.4, recodificado).
#  uso: python realtime88.py [--mode arquivo|vivo] [--seconds 12]   (77 sem navegador)

import argparse, json, os, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import realtime83                                              # noqa: E402

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
LIBRARY = os.path.join(RES, "realtime88-library")
VIDEO = "teste88"
FRAMES, FPS = realtime83.FRAMES, realtime83.FPS


def box(n):
    return 20 + (n * 7) % 500, 300 - (n % 40), 40 + n % 20, 30


def caption(n):
    n %= FRAMES
    return "A" if 30 <= n < 60 else "B" if 150 <= n < 180 else ""


def generate():
    folder = os.path.join(LIBRARY, VIDEO)
    mp4 = os.path.join(folder, "source.mp4")
    if not os.path.exists(mp4):
        realtime83.generate_video(mp4 + ".tmp.mp4", 0)
        os.replace(mp4 + ".tmp.mp4", mp4)
    with open(os.path.join(folder, "objects.txt"), "w", encoding="utf-8") as f:
        f.write("# t_ms x y width height label (8.8)\n")
        for n in range(FRAMES):
            x, y, w, h = box(n)
            f.write("%d %d %d %d %d q%d\n" % (round(n * 1000 / FPS), x, y, w, h, n))
    with open(os.path.join(folder, "subtitles.vtt"), "w", encoding="utf-8") as f:
        f.write("WEBVTT\n\n1\n00:00:01.000 --> 00:00:02.000\nA\n\n2\n00:00:05.000 --> 00:00:06.000\nB\n")


JS = r"""
(async () => {
  const seconds = %SECONDS%;
  const r = {};
  const api = async (route, body) => {
    const o = {method: body === undefined ? 'GET' : 'POST'};
    if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o);
    return {status: x.status, j: await x.json().catch(() => null)};
  };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 50)); } return false; };
  const s = await api('session', %BODY%);
  if (!s.j || !s.j.ok) return {error: 'session: ' + JSON.stringify(s)};
  const id = r.id = s.j.id; r.session = s.j;
  const pc = new RTCPeerConnection();
  const boxes = new Map(), subtitles = [], epochs = new Set();
  let messageList = 0;
  const dc = pc.createDataChannel('channel88');
  dc.onmessage = e => { try { const o = JSON.parse(e.data); if (!o.meta) return; messageList++; epochs.add(o.e);
    if (o.type === 'box') boxes.set(o.ts, o); else if (o.type === 'subtitle') subtitles.push(o); } catch (x) {} };
  pc.addTransceiver('video', {direction: 'recvonly'});
  const frames = [];
  pc.ontrack = ev => {
    const v = document.createElement('video'); v.muted = true; v.playsInline = true; v.srcObject = new MediaStream([ev.track]);
    document.body.appendChild(v); v.play().catch(() => {});
    const screen = document.createElement('canvas'); screen.width = 640; screen.height = 360;
    const ctx = screen.getContext('2d', {willReadFrequently: true});
    const le = (now, md) => {
      if (v.videoWidth) {
        ctx.drawImage(v, 0, 0, 640, 360);
        const px = ctx.getImageData(0, 180, 640, 1).data;
        let num = 0;
        for (let b = 0; b < 12; b++) { const at = (2 * (16 + b * 24) + 18) * 4; if ((px[at] + px[at + 1] + px[at + 2]) / 3 > 128) num |= 1 << b; }
        frames.push([md.rtpTimestamp >>> 0, num]);
      }
      v.requestVideoFrameCallback(le);
    };
    v.requestVideoFrameCallback(le);
  };
  pc.onicecandidate = e => { api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
  const of = await pc.createOffer(); await pc.setLocalDescription(of);
  const a = await api('offer/' + id, of.sdp);
  if (!a.j || !a.j.ok) return {error: 'offer refused: ' + JSON.stringify(a.j)};
  await pc.setRemoteDescription({type: 'answer', sdp: a.j.sdp});
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  r.channelOpened = await wait(() => dc.readyState === 'open', 10000);
  if (!r.didConnect) return r;
  await new Promise(z => setTimeout(z, seconds * 1000));
  r.server = (await api('state/' + id)).j;
  /* a legenda ativa num timestamp: a ultima que comecou ate ele e ainda nao acabou (32 bits) */
  const active = ts => { let t = ''; for (const l of subtitles) { const d = (ts - l.ts) >>> 0, dur = (l.end_ts - l.ts) >>> 0; if (d < dur) t = l.text; } return t; };
  r.frames = frames.map(([ts, num]) => { const c = boxes.get(ts); return [num, c ? c.label : null, c ? [c.x, c.y, c.w, c.h] : null, active(ts), c ? c.e : null]; });
  r.messageList = messageList; r.subtitles = subtitles.map(l => [l.text, l.e, (l.end_ts - l.ts) >>> 0]); r.epochs = [...epochs];
  pc.close();
  await api('close/' + id, '');
  return r;
})()
"""


def check(r, seconds):
    errors_list = []
    if r.get("error") or not r.get("didConnect") or not r.get("channelOpened"):
        return ["did not run: %s" % (r.get("error") or "connected %s, channel %s" % (r.get("didConnect"), r.get("channelOpened")))], {}
    # os 3 primeiros quadros apresentados ficam de fora: na primeira chamada do
    # requestVideoFrameCallback o video ja andou (o drawImage desenha um quadro adiante do
    # rtpTimestamp que veio na chamada; visto no modo vivo: timestamp do quadro 0, imagem do 2)
    q = (r.get("frames") or [])[3:]
    with_box = [x for x in q if x[1] is not None]
    deviation = [x for x in with_box if x[1] != "q%d" % (x[0] % FRAMES)]
    position = [x for x in with_box if x[1] == "q%d" % (x[0] % FRAMES) and list(x[2]) != list(box(x[0] % FRAMES))]
    wrong_caption = [x for x in q if x[3] != caption(x[0])]
    seen = {t: sum(1 for x in q if x[3] == t) for t in ("A", "B")}
    epochs2 = [x for x in with_box if x[4] == 2]
    srv = (r.get("server") or {}).get("metadata") or {}
    res = {"frames": len(q), "withBox": len(with_box), "offset": len(deviation), "wrongPosition": len(position), "wrongSubtitle": len(wrong_caption),
           "subtitlesSeen": seen, "framesOfEpoch2": len(epochs2), "subtitles": r.get("subtitles"), "server": srv}
    if len(q) < 20 * seconds: errors_list.append("only %d frames presented in %d s" % (len(q), seconds))
    if len(with_box) < 0.95 * len(q): errors_list.append("only %d of %d frames with the box" % (len(with_box), len(q)))
    if deviation: errors_list.append("%d frames with the box of another frame (e.g. %s)" % (len(deviation), deviation[:5]))
    if position: errors_list.append("%d boxes with the wrong position (e.g. %s)" % (len(position), position[:3]))
    if wrong_caption: errors_list.append("%d frames with the wrong caption (e.g. %s)" % (len(wrong_caption), wrong_caption[:5]))
    if seen["A"] < 20 or seen["B"] < 20: errors_list.append("captions seen: %s (~30 frames each expected)" % seen)
    if seconds > 9 and len(epochs2) < 20: errors_list.append("the wrap to the start (epoch 2) had %d frames with a box" % len(epochs2))
    if srv.get("badLines") or srv.get("failures") or srv.get("objects") != FRAMES or srv.get("subtitles") != 2:
        errors_list.append("the server: %s" % json.dumps(srv))
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--mode", choices=("file", "live"))
    ap.add_argument("--seconds", type=int, default=12)
    a = ap.parse_args()
    nav = find_browser(a.browser)
    if not nav:
        print("browser not found")
        return 77
    if not os.path.exists(SERVER):
        print("without", SERVER); return 1
    if not realtime83.free_port(PORT):
        print("port %d is busy (another appservertester?)" % PORT); return 1
    os.makedirs(RES, exist_ok=True)
    generate()
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime88-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    failures = []
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer"); return 1
        for mode in [m for m in ("file", "live") if not a.mode or m == a.mode]:
            print("[%s] %s, %d s" % (time.strftime("%H:%M:%S"), mode, a.seconds), flush=True)
            body = "video=%s%s" % (VIDEO, "&mode=live" if mode == "live" else "")
            js = JS.replace("%SECONDS%", str(a.seconds)).replace("%BODY%", json.dumps(body))
            try:
                with Browser(nav, extras=["--allow-loopback-in-peer-connection"], url="http://127.0.0.1:%d/" % PORT) as n:
                    r = n.cdp.js(js)
                    r = r if isinstance(r, dict) else {"error": "result: %r" % (r,)}
                    r["console"] = n.cdp.errors_list()[:5]
            except (Failure, OSError) as e:
                r = {"error": str(e)}
            with open(os.path.join(RES, "realtime88-%s.json" % mode), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False)
            errors_list, res = check(r, a.seconds)
            print("%-7s %s %s" % (mode, "OK" if not errors_list else "FAILED", json.dumps(res, ensure_ascii=False)), flush=True)
            failures += ["%s: %s" % (mode, e) for e in errors_list]
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
        log.close()
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
