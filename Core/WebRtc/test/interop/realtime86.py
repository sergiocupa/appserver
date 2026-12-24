#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.6 (servidor -> navegador): o audio de um video da biblioteca chega ao Chrome em Opus,
#  junto e em sincronia com o video. Gera um MP4 como o da 8.3 (640x360, 30 qps, quadro de fundo
#  claro a cada 30, ou seja, a cada segundo) com uma faixa AAC a 44,1 kHz estereo (o servidor
#  reamostra para 48 kHz) que tem um bipe de 100 ms a 1 kHz em cada quadro claro. O appservertester
#  (REALTIME_VIDEO_LIBRARY propria) manda o arquivo: sem recodificar o video (8.3, "video=teste86") e ao
#  vivo, recodificado (8.4, "&mode=live"); nos dois papeis de oferta. O audio sai do gw_opus
#  (AAC -> Opus) no mesmo relogio do video.
#  Confere, na pagina do Chrome:
#   - a trilha de audio chega em Opus (48 kHz, 2 canais) e o Chrome recebe ~50 pacotes por segundo;
#   - os quadros claros (lidos da trilha de video) e os bipes (analisador do audio que chega): cada
#     bipe tem um quadro claro perto, e a defasagem bipe - quadro claro fica perto de zero
#     (|mediana| <= 100 ms) e estavel (diferenca entre o 9o e o 1o decil <= 60 ms) -- o audio nao
#     escorrega do video, nem na volta ao comeco do arquivo (o arquivo tem 8 s, a rodada 35);
#   - o servidor manda o audio sem falha e sem erro de decodificacao do AAC.
#  uso: python realtime86.py [--mode arquivo|vivo] [--role chrome|server] [--seconds 35]   (77 sem navegador)

import argparse, json, math, os, shutil, statistics, struct, subprocess, sys, time, wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import ffmpeg_media                                          # noqa: E402
import realtime83                                              # noqa: E402  (porta_livre, espera_servidor)

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
LIBRARY = os.path.join(RES, "realtime86-library")
VIDEO = "teste86"
# Chrome's A/V sync starts 60-320 ms off and takes 10-20 s to settle (four 60 s sessions, 30/11):
# with 6 s discarded, 3 of 4 failed on that settling alone; from 10 s on, none did.
SETTLE_MS = 15000
L, A, FRAMES, FPS, HZ = 640, 360, 240, 30, 44100


def generate_video():
    destination = os.path.join(LIBRARY, VIDEO, "source.mp4")
    if os.path.exists(destination):
        return destination
    ff, _ = ffmpeg_media.find()
    if not ff:
        raise RuntimeError("no FFmpeg")
    os.makedirs(os.path.dirname(destination), exist_ok=True)
    wav = os.path.join(RES, "realtime86-audio.wav")
    n = HZ * FRAMES // FPS
    with wave.open(wav, "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(HZ)
        frames_list = bytearray()
        for i in range(n):
            t = i / HZ
            v = int(15000 * math.sin(2 * math.pi * 1000 * t)) if (t % 1.0) < 0.1 else 0   # bipe no comeco de cada segundo
            frames_list += struct.pack("<hh", v, v)
        w.writeframes(bytes(frames_list))
    cmd = [ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pixel_format", "rgb24",
           "-video_size", "%dx%d" % (L, A), "-framerate", str(FPS), "-i", "pipe:0", "-i", wav,
           "-c:v", "libx264", "-preset", "veryfast", "-profile:v", "high", "-pix_fmt", "yuv420p",
           "-x264-params", "bframes=0:keyint=60:min-keyint=60:scenecut=0", "-c:a", "aac", "-b:a", "128k", "-ar", str(HZ), "-ac", "2",
           "-shortest", "-movflags", "+faststart", destination]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as p:
        for k in range(FRAMES):
            background = 220 if k % 30 == 0 else 40
            line = bytes([background, background, background]) * L
            bits = bytearray(line)
            for bit in range(12):
                color = b"\xff\xff\xff" if k & (1 << bit) else b"\x00\x00\x00"
                x0 = 2 * (16 + bit * 24)
                bits[x0 * 3:(x0 + 36) * 3] = color * 36
            q = bytearray()
            for y in range(A):
                q += bits if 70 <= y < 290 else line
            p.stdin.write(q)
        p.stdin.close()
        if p.wait() != 0:
            raise RuntimeError("FFmpeg failed to generate the video")
    return destination


JS = r"""
(async () => {
  const role = %ROLE%, seconds = %SECONDS%;
  const r = {role};
  const api = async (route, body) => {
    const o = {method: body === undefined ? 'GET' : 'POST'};
    if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o);
    return {status: x.status, j: await x.json().catch(() => null)};
  };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 50)); } return false; };
  const s = await api('session', %BODY%);
  if (!s.j || !s.j.ok) return {role, error: 'session: ' + JSON.stringify(s)};
  const id = r.id = s.j.id;
  r.session = s.j;
  const pc = new RTCPeerConnection();
  let vtrack = null, atrack = null;
  pc.ontrack = e => { if (e.track.kind === 'video') vtrack = e.track; else atrack = e.track; };
  pc.onicecandidate = e => api('candidate/' + id, e.candidate ? e.candidate.candidate : '');
  if (role === 'chrome') {
    pc.addTransceiver('video', {direction: 'recvonly'});
    pc.addTransceiver('audio', {direction: 'recvonly'});
    const of = await pc.createOffer(); await pc.setLocalDescription(of);
    const a = await api('offer/' + id, of.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'offer refused: ' + JSON.stringify(a.j)};
    await pc.setRemoteDescription({type: 'answer', sdp: a.j.sdp});
  } else {
    const o = await api('server-offer/' + id);
    if (!o.j || !o.j.ok) return {role, error: 'offer do server: ' + JSON.stringify(o.j)};
    await pc.setRemoteDescription({type: 'offer', sdp: o.j.sdp});
    const an = await pc.createAnswer(); await pc.setLocalDescription(an);
    const a = await api('answer/' + id, an.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'reply refused: ' + JSON.stringify(a.j)};
  }
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  if (!r.didConnect) return r;
  await wait(() => vtrack && atrack, 5000);
  if (!atrack || !vtrack) { r.error = 'trackList: video ' + !!vtrack + ', audio ' + !!atrack; return r; }
  /* audio: o Chrome so entrega o audio remoto ao AudioContext com a trilha tocando num elemento */
  const el = document.createElement('audio'); el.muted = true; el.srcObject = new MediaStream([atrack]); el.play().catch(() => {});
  const ctx = new AudioContext();
  const source = ctx.createMediaStreamSource(new MediaStream([atrack]));
  const an = ctx.createAnalyser(); an.fftSize = 512; source.connect(an);
  const muted = ctx.createGain(); muted.gain.value = 0; an.connect(muted); muted.connect(ctx.destination);
  await ctx.resume();
  const samples = new Uint8Array(512), beeps = [], brights = [];
  let high = false, bright = false, isActive = true;
  const timer = setInterval(() => {
    an.getByteTimeDomainData(samples);
    let e = 0; for (const x of samples) e += (x - 128) * (x - 128);
    const now = e / samples.length > 40;
    if (now && !high) beeps.push(performance.now());
    high = now;
  }, 5);
  /* quadros claros pela trilha (como na 4.6): o instante em que o Chrome entrega o quadro */
  const reader = new MediaStreamTrackProcessor({track: vtrack.clone()}).readable.getReader();
  const cv = new OffscreenCanvas(160, 90), c2 = cv.getContext('2d', {willReadFrequently: true});
  (async () => {
    while (isActive) {
      const {value: f, done} = await reader.read();
      if (done) break;
      const t = performance.now();
      c2.drawImage(f, 0, 0, 160, 90); f.close();
      const b = c2.getImageData(4, 8, 1, 1).data[0] > 120;          /* fundo, acima dos bits */
      if (b && !bright) brights.push(t);
      bright = b;
    }
  })();
  await new Promise(z => setTimeout(z, seconds * 1000));
  isActive = false; clearInterval(timer);
  r.beeps = beeps; r.brights = brights;
  r.server = (await api('state/' + id)).j;
  for (const v of (await pc.getStats()).values()) {
    if (v.type === 'inbound-rtp' && v.kind === 'audio') r.inboundAudio = {packets: v.packetsReceived, lost: v.packetsLost, samples: v.totalSamplesReceived, concealed: v.concealedSamples, codecId: v.codecId};
    if (v.type === 'codec' && /opus/i.test(v.mimeType || '')) r.codecAudio = {mime: v.mimeType, rate: v.clockRate, channels: v.channels, fmtp: v.sdpFmtpLine};
  }
  pc.close(); await ctx.close();
  await api('close/' + id, '');
  return r;
})()
"""


def run_(browser_exe, role, mode, seconds):
    body = "video=%s%s" % (VIDEO, "&mode=live" if mode == "live" else "")
    js = JS.replace("%ROLE%", json.dumps(role)).replace("%SECONDS%", str(seconds)).replace("%BODY%", json.dumps(body))
    try:
        with Browser(browser_exe, extras=["--allow-loopback-in-peer-connection", "--autoplay-policy=no-user-gesture-required"], url="http://127.0.0.1:%d/" % PORT) as nav:
            r = nav.cdp.js(js)
            r = r if isinstance(r, dict) else {"role": role, "error": "result: %r" % (r,)}
            r["console"] = nav.cdp.errors_list()[:5]
    except (Failure, OSError) as e:
        r = {"role": role, "error": str(e)}
    return r


def check(r, seconds):
    errors_list, res = [], {}
    if r.get("error") or not r.get("didConnect"):
        return ["did not run: %s" % (r.get("error") or "did not connect")], res
    ia, ca = r.get("inboundAudio") or {}, r.get("codecAudio") or {}
    srv = (r.get("server") or {}).get("audio") or {}
    res["audio"] = {"chrome": ia, "codec": ca, "server": srv}
    if not r.get("session", {}).get("audio"):
        errors_list.append("the server did not open the file audio: %s" % json.dumps(r.get("session")))
    if not ca or ca.get("rate") != 48000 or ca.get("channels") != 2:
        errors_list.append("the audio did not arrive in stereo 48 kHz Opus: %s" % json.dumps(ca))
    if (ia.get("packets") or 0) < 40 * (seconds - 2):
        errors_list.append("Chrome received %s audio packets in %s s (~50/s expected)" % (ia.get("packets"), seconds))
    if (srv.get("delayMaxMs") or 0) > 100:
        errors_list.append("the server sent audio %s ms late (did the source stop? Chrome raises the delay and sync slides)" % srv.get("delayMaxMs"))
    if srv.get("failures") or srv.get("errors"):
        errors_list.append("the server: %s" % json.dumps(srv))
    # pares bipe -> quadro claro mais perto (a 1 s um do outro: o mais perto e o mesmo segundo)
    beeps_list, bright_ones = r.get("beeps") or [], r.get("brights") or []
    # the beeps of the first ACOMODA_MS are left out of the limits (Chrome is still settling);
    # the offset of the first pairs is only reported (inicio_ms)
    unpack, beginning = [], []
    start = beeps_list[0] if beeps_list else 0
    for b in beeps_list:
        c = min(bright_ones, key=lambda c: abs(c - b)) if bright_ones else None
        if c is not None and abs(b - c) < 400:
            (unpack if b - start >= SETTLE_MS else beginning).append(round(b - c, 1))
    unpack_order = sorted(unpack)
    res["sync"] = {"beeps": len(beeps_list), "brights": len(bright_ones), "pairs": len(unpack), "start_ms": beginning[:3],
                        "median_ms": round(statistics.median(unpack), 1) if unpack else None,
                        "d1_ms": unpack_order[len(unpack_order) // 10] if unpack else None, "d9_ms": unpack_order[len(unpack_order) * 9 // 10] if unpack else None}
    if len(unpack) < 0.7 * (seconds - 3 - SETTLE_MS / 1000):
        errors_list.append("only %d beeps with a bright frame nearby (beeps %d, bright %d)" % (len(unpack), len(beeps_list), len(bright_ones)))
    elif abs(statistics.median(unpack)) > 100:
        errors_list.append("offset beep - bright frame of %.0f ms (median): %s" % (statistics.median(unpack), unpack))
    elif unpack_order[len(unpack_order) * 9 // 10] - unpack_order[len(unpack_order) // 10] > 60:
        errors_list.append("the offset varies too much (does the audio slide?): %s" % unpack)
    return errors_list + list(r.get("console") or []), res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--mode", choices=("file", "live"))
    ap.add_argument("--role", choices=("chrome", "server"))
    ap.add_argument("--seconds", type=int, default=35)
    a = ap.parse_args()
    nav = find_browser(a.browser)
    if not nav:
        print("browser not found")
        return 77
    if not os.path.exists(SERVER):
        print("without", SERVER)
        return 1
    if not realtime83.free_port(PORT):
        print("port %d is busy (another appservertester?)" % PORT)
        return 1
    os.makedirs(RES, exist_ok=True)
    generate_video()
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime86-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    rounds = [(m, p) for m in ("file", "live") for p in ("chrome", "server")
               if (not a.mode or m == a.mode) and (not a.role or p == a.role)]
    failures = []
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer")
            return 1
        for mode, role in rounds:
            print("[%s] %s %s" % (time.strftime("%H:%M:%S"), mode, role), flush=True)
            r = run_(nav, role, mode, a.seconds)
            with open(os.path.join(RES, "realtime86-%s-%s.json" % (mode, role)), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False, indent=1)
            errors_list, res = check(r, a.seconds)
            print("%-7s %-6s %s %s" % (mode, role, "OK" if not errors_list else "FAILED", json.dumps(res, ensure_ascii=False)), flush=True)
            failures += ["%s/%s: %s" % (mode, role, e) for e in errors_list]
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
