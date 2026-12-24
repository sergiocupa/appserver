#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.9: gravacao continua e composicao reais pelo MediaGateway.
#
#  Rodada "partes": o Chrome manda a camera falsa da 8.5 (numero de cada quadro em 12 bits, ciclo de
#  150) e o microfone; o servidor grava em MP4 de partes de 2 s ("parte=2000", frag_continuous). Aos
#  5 s a camera passa a 320x180 (applyConstraints: SPS novo). Confere:
#   - sem buraco: o CRC32c das NALs de cada amostra de todas as partes, em ordem, e a sequencia do
#     que o Chrome mandou (Encoded Transform no remetente), sem faltar nem sobrar nada no meio;
#   - cada parte comeca num quadro-chave, decodifica no FFmpeg, e o numero do primeiro quadro de uma
#     parte e o seguinte ao do ultimo da anterior;
#   - cada parte tem audio com a duracao do video (+-0,1 s) e quase nenhum pacote fica sem
#     referencia (a emenda nao perde audio; a primeira parte espera o SR do audio, ~2,4 s);
#   - as partes tem ~2 s (nenhuma passa de 2,6 s, menos a primeira, a ultima e a da troca), a troca de
#     resolucao abriu uma parte nova (320x180) em vez de parar, e a chamada na thread de rede foi
#     curta (a escrita e da thread da gravacao).
#  Rodada "composicao": dois videos da biblioteca lado a lado ("video=a&video2=b&mode=live"): a e o
#  da 8.3 (640x360, 30 qps, numeros 0..239), b e 320x180 a 15 qps com os numeros 2048+k (k 0..119),
#  escalado para a metade direita. Para cada quadro apresentado o Chrome le os dois numeros: a tela
#  tem 1280x360, a metade esquerda anda de 1 em 1 e a direita tem o b certo para o tempo de a
#  (k = n_a / 2, um quadro de folga), nos dois sentidos da volta do arquivo.
#  uso: python realtime89.py [--round partes|composicao] [--seconds 12]   (77 sem navegador)

import argparse, json, os, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import ffmpeg_media                                          # noqa: E402
import realtime83, realtime85                                    # noqa: E402

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
LIBRARY = os.path.join(RES, "realtime89-library")
NAME = "p89"
CYCLE = realtime85.FRAMES


def generate_b(destination):
    """320x180, 15 qps, 120 quadros com 2048+k nas barras (as da 8.3 na metade do tamanho)."""
    ff, _ = ffmpeg_media.find()
    os.makedirs(os.path.dirname(destination), exist_ok=True)
    L, A = 320, 180
    cmd = [ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", "%dx%d" % (L, A),
           "-framerate", "15", "-i", "pipe:0", "-an", "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
           "-x264-params", "bframes=0:keyint=30:min-keyint=30:scenecut=0", destination]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as p:
        for k in range(120):
            n = 2048 + k
            background = bytes([60, 60, 60]) * L
            bits = bytearray(background)
            for bit in range(12):
                color = b"\xff\xff\xff" if n & (1 << bit) else b"\x00\x00\x00"
                x0 = 16 + bit * 24
                bits[x0 * 3:(x0 + 18) * 3] = color * 18
            q = bytearray()
            for y in range(A):
                q += bits if 35 <= y < 145 else background
            p.stdin.write(q)
        p.stdin.close()
        if p.wait() != 0:
            raise RuntimeError("FFmpeg failed to generate video b")


def prepare_library():
    shutil.rmtree(LIBRARY, ignore_errors=True)
    a = os.path.join(LIBRARY, "a89", "source.mp4")
    realtime83.generate_video(a, 0)
    generate_b(os.path.join(LIBRARY, "b89", "source.mp4"))


JS_PARTS = r"""
(async () => {
  const seconds = %SECONDS%;
  const r = {};
  const api = async (route, body) => { const o = {method: body === undefined ? 'GET' : 'POST'}; if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o); return {status: x.status, j: await x.json().catch(() => null)}; };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 100)); } return false; };
  const s = await api('session', 'record=%NAME%&format=mp4&part=2000');
  if (!s.j || !s.j.ok) return {error: 'session: ' + JSON.stringify(s)};
  const id = s.j.id;
  const cam = await navigator.mediaDevices.getUserMedia({video: {width: 640, height: 360, frameRate: 30}, audio: {echoCancellation: false, noiseSuppression: false, autoGainControl: false}});
  const trackTime = cam.getVideoTracks()[0], mic = cam.getAudioTracks()[0];
  const pc = new RTCPeerConnection({encodedInsertableStreams: true});
  const T = new Uint32Array(256);
  for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? (c >>> 1) ^ 0x82F63B78 : c >>> 1; T[i] = c >>> 0; }
  const crc32c = (crc, d, a, b) => { crc = (~crc) >>> 0; for (let i = a; i < b; i++) crc = T[(crc ^ d[i]) & 255] ^ (crc >>> 8); return (~crc) >>> 0; };
  const vcl = buf => { const d = new Uint8Array(buf); const start = [];
    for (let i = 0; i + 2 < d.length; i++) if (d[i] === 0 && d[i + 1] === 0 && d[i + 2] === 1) { start.push(i + 3); i += 2; }
    let c = 0, n = 0, key = 0;
    for (let k = 0; k < start.length; k++) { let end = k + 1 < start.length ? start[k + 1] - 3 : d.length; while (end > start[k] && d[end - 1] === 0) end--;
      const t = d[start[k]] & 31; if (t >= 1 && t <= 5) { c = crc32c(c, d, start[k], end); n++; if (t === 5) key = 1; } }
    return [c, n, key]; };
  const sentCount = [];
  const tx = pc.addTransceiver(trackTime, {direction: 'sendonly'});
  const caps = RTCRtpSender.getCapabilities('video').codecs;
  const h264 = caps.filter(c => c.mimeType === 'video/H264' && /packetization-mode=1/.test(c.sdpFmtpLine || ''));
  tx.setCodecPreferences([...h264, ...caps.filter(c => c.mimeType !== 'video/H264')]);
  const sv = tx.sender.createEncodedStreams();
  sv.readable.pipeThrough(new TransformStream({transform(f, k) { const [crc, n, key] = vcl(f.data); if (n) sentCount.push([crc, n, key]); k.enqueue(f); }})).pipeTo(sv.writable);
  const pr = tx.sender.getParameters(); pr.degradationPreference = 'maintain-resolution'; await tx.sender.setParameters(pr).catch(() => {});
  const ta = pc.addTransceiver(mic, {direction: 'sendonly'}); const sa = ta.sender.createEncodedStreams(); sa.readable.pipeTo(sa.writable);
  pc.onicecandidate = e => { api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
  const of = await pc.createOffer(); await pc.setLocalDescription(of);
  const a = await api('offer/' + id, of.sdp);
  if (!a.j || !a.j.ok) return {error: 'offer refused: ' + JSON.stringify(a.j)};
  await pc.setRemoteDescription({type: 'answer', sdp: a.j.sdp});
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  if (!r.didConnect) return r;
  await new Promise(z => setTimeout(z, 5000));
  r.swap = await trackTime.applyConstraints({width: 320, height: 180}).then(() => trackTime.getSettings().width + 'x' + trackTime.getSettings().height).catch(e => 'error: ' + e);
  await new Promise(z => setTimeout(z, (seconds - 5) * 1000));
  trackTime.enabled = false; trackTime.stop(); mic.stop();
  await new Promise(z => setTimeout(z, 1500));
  r.server = (await api('state/' + id)).j;
  r.sentCount = sentCount;
  pc.close();
  await api('close/' + id, '');
  r.listed = await wait(async () => { r.overall = (await api('state')).j; return ((r.overall || {}).recordings || []).some(g => g.name === '%NAME%'); }, 30000);
  return r;
})()
"""

JS_COMP = r"""
(async () => {
  const seconds = %SECONDS%;
  const r = {};
  const api = async (route, body) => { const o = {method: body === undefined ? 'GET' : 'POST'}; if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o); return {status: x.status, j: await x.json().catch(() => null)}; };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 50)); } return false; };
  const s = await api('session', 'video=a89&video2=b89&mode=live');
  if (!s.j || !s.j.ok) return {error: 'session: ' + JSON.stringify(s)};
  const id = s.j.id; r.session = s.j;
  const pc = new RTCPeerConnection();
  pc.addTransceiver('video', {direction: 'recvonly'});
  const frames = [];
  pc.ontrack = ev => {
    const v = document.createElement('video'); v.muted = true; v.playsInline = true; v.srcObject = new MediaStream([ev.track]);
    document.body.appendChild(v); v.play().catch(() => {});
    const screen = document.createElement('canvas'); let ctx = null;
    const le = () => {
      if (v.videoWidth) {
        if (screen.width !== v.videoWidth) { screen.width = v.videoWidth; screen.height = v.videoHeight; ctx = screen.getContext('2d', {willReadFrequently: true}); }
        ctx.drawImage(v, 0, 0);
        const w = screen.width, h = screen.height, px = ctx.getImageData(0, Math.round(h / 2), w, 1).data;
        const number = x0 => { let n = 0; for (let b = 0; b < 12; b++) { const at = Math.round(x0 + (2 * (16 + b * 24) + 18) * (w / 2) / 640) * 4; if ((px[at] + px[at + 1] + px[at + 2]) / 3 > 128) n |= 1 << b; } return n; };
        frames.push([number(0), number(w / 2), w, h]);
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
  if (!r.didConnect) return r;
  await new Promise(z => setTimeout(z, seconds * 1000));
  r.server = (await api('state/' + id)).j;
  r.frames = frames.slice();   // a copy: a callback pending after pc.close() still pushes an empty frame (0, 0)
  pc.close();
  await api('close/' + id, '');
  return r;
})()
"""


def run_(nav, js, camera):
    try:
        kw = {"camera_y4m": realtime85.CAMERA, "microphone_wav": realtime85.MICROPHONE} if camera else {}
        with Browser(nav, extras=["--allow-loopback-in-peer-connection"], url="http://127.0.0.1:%d/" % PORT, **kw) as n:
            r = n.cdp.js(js)
            r = r if isinstance(r, dict) else {"error": "result: %r" % (r,)}
            r["console"] = n.cdp.errors_list()[:5]
    except (Failure, OSError) as e:
        r = {"error": str(e)}
    return r


def check_parts(r):
    errors_list = []
    if r.get("error") or not r.get("didConnect"):
        return ["did not run: %s" % (r.get("error") or "did not connect")], {}
    grav = next((g for g in (r.get("overall") or {}).get("recordings", []) if g.get("name") == NAME), None)
    res = {"swap": r.get("swap"), "sentCount": len(r.get("sentCount") or []), "recording": grav}
    if not grav or not grav.get("published"):
        return ["the recording was not published: %s" % json.dumps(grav)], res
    folder = os.path.join(LIBRARY, NAME)
    lines = [l.split() for l in open(os.path.join(folder, "partes.txt"), encoding="utf-8") if l.strip() and not l.startswith("#")]
    parts = [{"name": l[0], "begin": int(l[1]), "dur": int(l[2]), "frames": int(l[3]), "res": "%sx%s" % (l[4], l[5])} for l in lines]
    res["parts"] = parts
    am, last, splices, starting, decoding = [], None, [], 0, 0
    for p in parts:
        arq = os.path.join(folder, p["name"], "source.mp4")
        a = realtime85.mp4_samples(arq)
        starting += bool(a and a[0][2])
        am += a
        nums, w, h = realtime85.numbers(arq)
        decoding += bool(nums) and "%dx%d" % (w, h) == p["res"] and len(nums) == len(a)
        if nums and last is not None:
            splices.append((last, nums[0]))
        if nums:
            last = nums[-1]
    env = [tuple(m) for m in r["sentCount"]]
    gr = [tuple(x) for x in am]
    j = env.index(gr[0]) if gr and gr[0] in env else -1
    equal_ones = j >= 0 and env[j:j + len(gr)] == gr
    leftover = len(env) - (j + len(gr)) if j >= 0 else None
    res.update({"samples": len(gr), "startInSent": j, "same": equal_ones, "notRecordedAtEnd": leftover, "startOnKey": starting,
                "decodes": decoding, "splices": splices})
    ct = grav
    if len(parts) < 4: errors_list.append("only %d parts in %s s" % (len(parts), "~12"))
    if not equal_ones: errors_list.append("the samples of the parts are not the sequence sent (start %d)" % j)
    if leftover is None or leftover > 3: errors_list.append("%s frames sent at the end were not recorded" % leftover)
    if j > 0 and any(m[2] for m in env[:j]): errors_list.append("the recording started after a sent key frame (%d frames lost at the start)" % j)
    if starting != len(parts): errors_list.append("%d of %d parts start on a key frame" % (starting, len(parts)))
    if decoding != len(parts): errors_list.append("%d of %d parts decode in FFmpeg with the right resolution and frames" % (decoding, len(parts)))
    # o Chrome as vezes manda a mesma imagem da camera falsa duas vezes (o quadro-chave pedido na
    # emenda pode repetir o numero): o seguinte e o mesmo numero ou o proximo; o que nao pode e pular
    for a_, b_ in splices:
        if b_ not in (a_, (a_ + 1) % CYCLE): errors_list.append("gap between parts: the last frame of one is %d, the first of the next %d" % (a_, b_))
    resolutions = [p["res"] for p in parts]
    if "320x180" not in resolutions or ct.get("parameterChanges", 0) < 1:
        errors_list.append("the resolution change did not open a new part: %s, swaps %s" % (resolutions, ct.get("parameterChanges")))
    i_swap = resolutions.index("320x180") if "320x180" in resolutions else -1
    long_ones = [p for k, p in enumerate(parts[:-1]) if p["dur"] > 2600 and k != i_swap - 1 and not (k == 0 and p["dur"] < 10000)]
    if long_ones: errors_list.append("parts longer than 2.6 s: %s" % long_ones)
    # audio: cada parte tem o dela, com a duracao do video (+-0,1 s); quase nada sem referencia
    ff, fp = ffmpeg_media.find()
    durs = []
    for p in parts:
        o = subprocess.run([fp, "-v", "error", "-show_entries", "stream=codec_type,duration", "-of", "csv=p=0", os.path.join(folder, p["name"], "source.mp4")], capture_output=True, text=True).stdout.split()
        d = {x.split(",")[0]: float(x.split(",")[1]) for x in o if "," in x}
        durs.append((round(d.get("video", 0), 3), round(d.get("audio", -1), 3)))
    res["durationsVideoAudio"] = durs
    without_audio = [i + 1 for i, (v, a_) in enumerate(durs) if a_ < 0 or abs(v - a_) > 0.1]
    if without_audio: errors_list.append("parts without audio or with audio of another duration: %s (%s)" % (without_audio, durs))
    if ct.get("audioWithoutReference", 0) > 5: errors_list.append("%s audio packets without reference (lost at the splices?)" % ct.get("audioWithoutReference"))
    if ct.get("callMaxUs", 0) > 5000: errors_list.append("the call on the network thread took %s us" % ct.get("callMaxUs"))
    if ct.get("queueDropped") or ct.get("failed"): errors_list.append("the recording: %s" % json.dumps(ct))
    return errors_list, res


def check_composition(r, seconds):
    errors_list = []
    if r.get("error") or not r.get("didConnect"):
        return ["did not run: %s" % (r.get("error") or "did not connect")], {}
    q = (r.get("frames") or [])[3:]   # os primeiros: o drawImage do primeiro requestVideoFrameCallback desenha adiante
    sizes = {"%dx%d" % (x[2], x[3]) for x in q}
    step = sum(1 for i in range(1, len(q)) if (q[i][0] - q[i - 1][0]) % 240 not in (1, 2))
    b_bad = [x for x in q if x[1] < 2048 or x[1] >= 2048 + 120]
    outside = [x for x in q if 2048 <= x[1] < 2168 and min((x[1] - 2048 - x[0] // 2) % 120, (x[0] // 2 - (x[1] - 2048)) % 120) > 1]
    wraps = sum(1 for i in range(1, len(q)) if q[i][0] < q[i - 1][0])
    res = {"frames": len(q), "sizes": sorted(sizes), "wrongStep": step, "bInvalid": len(b_bad), "bOutOfTime": len(outside), "laps": wraps,
           "session": r.get("session"), "examples": q[:3] + q[-3:]}
    if sizes != {"1280x360"}: errors_list.append("the screen is %s (expected 1280x360)" % sorted(sizes))
    if len(q) < 20 * seconds: errors_list.append("only %d frames presented in %d s" % (len(q), seconds))
    if step > len(q) * 0.02: errors_list.append("source a does not advance one by one in %d frames" % step)
    if b_bad: errors_list.append("%d frames without b in the right half (e.g. %s)" % (len(b_bad), b_bad[:3]))
    if len(outside) > len(q) * 0.05: errors_list.append("%d frames with b out of a's time (e.g. %s)" % (len(outside), outside[:5]))
    if seconds > 9 and wraps < 1: errors_list.append("the wrap to the start of the file did not appear")
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--round", dest="round_", choices=("parts", "composition"))
    ap.add_argument("--seconds", type=int, default=12)
    a = ap.parse_args()
    nav = find_browser(a.browser)
    if not nav:
        print("browser not found"); return 77
    if not os.path.exists(SERVER):
        print("without", SERVER); return 1
    if not realtime83.free_port(PORT):
        print("port %d is busy (another appservertester?)" % PORT); return 1
    os.makedirs(RES, exist_ok=True)
    realtime85.generate_camera(); realtime85.generate_microphone()
    prepare_library()
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime89-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    failures = []
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer"); return 1
        for round_ in [x for x in ("parts", "composition") if not a.round_ or x == a.round_]:
            print("[%s] %s, %d s" % (time.strftime("%H:%M:%S"), round_, a.seconds), flush=True)
            if round_ == "parts":
                r = run_(nav, JS_PARTS.replace("%SECONDS%", str(a.seconds)).replace("%NAME%", NAME), True)
                errors_list, res = check_parts(r)
            else:
                r = run_(nav, JS_COMP.replace("%SECONDS%", str(a.seconds)), False)
                errors_list, res = check_composition(r, a.seconds)
            with open(os.path.join(RES, "realtime89-%s.json" % round_), "w", encoding="utf-8") as f:
                json.dump({"r": r, "res": res}, f, ensure_ascii=False)
            print("%-10s %s %s" % (round_, "OK" if not errors_list else "FAILED", json.dumps(res, ensure_ascii=False)[:1500]), flush=True)
            failures += ["%s: %s" % (round_, e) for e in errors_list]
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
