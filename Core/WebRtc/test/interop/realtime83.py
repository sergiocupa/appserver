#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.3: arquivo da biblioteca -> navegador, sem recodificar. Gera um MP4 marcado (640x360,
#  30 qps, 240 quadros com o numero desenhado em 12 bits, uma faixa de ruido para os quadros
#  passarem de um pacote, H.264 High, GOP de 2 s, sem quadros B) numa biblioteca propria
#  (REALTIME_VIDEO_LIBRARY), e um igual com quadros B, que o servidor abre ao vivo, recodificado (o
#  WebRTC do Chrome nao reordena quadro B; a entrega dele e conferida na realtime84.py). Sobe o
#  appservertester e, pelo /api/realtime, o Chrome recebe o video nos dois papeis de oferta. Confere:
#   - o bitstream chega igual ao arquivo: o CRC32c das NALs de cada quadro codificado recebido
#     (Encoded Transform) e o que o servidor mandou pelo canal para aquele timestamp RTP;
#   - o Chrome decodifica: o numero de cada quadro mostrado anda de 1 em 1 (ciclo de 240), sem
#     quadro fora de ordem nem pulado em loopback, a ~30 qps; a volta ao comeco do arquivo continua;
#   - o servidor conta os quadros e os objetos, sem falha.
#  Rede ruim (--loss N, em %): um proxy UDP aqui no teste fica entre o Chrome e o servidor (o
#  Chrome so conhece o proxy; nenhum lado ve os candidatos do outro) e descarta N% dos pacotes nos
#  dois sentidos de 4 a 10 s. Confere: nenhum quadro estragado (CRC), nada fora de ordem, de volta
#  a ~30 qps nos 3 s finais, pedidos de quadro-chave do Chrome no maximo 1 a cada 200 ms, e que a
#  perda houve (pacotes descartados no proxy, NACK do Chrome, reenvios do servidor).
#  Sem o inicio do quadro-chave (--cut-key-start): o proxy derruba so o PRIMEIRO pacote de
#  cada quadro-chave do servidor para o Chrome (o GOP do video e de 60 quadros; o RTX passa). O
#  H.264 no RTP nao marca o comeco do quadro e o Chrome acha o comeco andando para tras: sem a
#  copia dos parametros que o servidor poe no quadro-chave (wrtc_fmt_nal.c), ele montava o IDR sem
#  SPS/PPS, recusava e pedia outro -- medido: nenhum quadro mostrado, 71 PLI. Confere: todos os
#  quadros-chave cortados, quase todos os quadros mostrados (desde o comeco), sem pulo, PLI <= 2.
#  uso: python realtime83.py [--role chrome|server] [--seconds 10] [--loss 5]   (77 sem navegador)

import argparse, json, os, random, select, shutil, socket, subprocess, sys, threading, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
from browser import Browser, find_browser, Failure   # noqa: E402
import ffmpeg_media                                          # noqa: E402

SERVER = os.path.join(ROOT, "x64", "Release", "appservertester.exe")
PORT = 1234
RES = os.path.join(HERE, "results")
LIBRARY = os.path.join(RES, "realtime83-library")
VIDEO = "teste83"
VIDEO_B = "teste83b"
L, A, FRAMES, FPS = 640, 360, 240, 30


def generate_video(destination, bframes=0, noise=60):
    """Os mesmos 12 bits da 4.3, o dobro do tamanho; fundo claro nos multiplos de 30."""
    ff, _ = ffmpeg_media.find()
    if not ff:
        raise RuntimeError("no FFmpeg")
    os.makedirs(os.path.dirname(destination), exist_ok=True)
    cmd = [ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pixel_format", "rgb24",
           "-video_size", "%dx%d" % (L, A), "-framerate", str(FPS), "-i", "pipe:0", "-an",
           "-c:v", "libx264", "-preset", "veryfast", "-profile:v", "high", "-pix_fmt", "yuv420p",
           "-x264-params", "bframes=%d:keyint=60:min-keyint=60:scenecut=0:open-gop=0" % bframes,
           "-movflags", "+faststart", destination]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as p:
        for n in range(FRAMES):
            background = 200 if n % 30 == 0 else 40
            background_row = bytes([background, background, background]) * L
            bit_row = bytearray(background_row)
            for bit in range(12):
                color = b"\xff\xff\xff" if n & (1 << bit) else b"\x00\x00\x00"
                x0 = 2 * (16 + bit * 24)
                bit_row[x0 * 3:(x0 + 36) * 3] = color * 36
            q = bytearray()
            for y in range(A):
                q += bit_row if 70 <= y < 290 else background_row
            # faixa de ruido embaixo (abaixo dos bits): quadros de varios KB, maiores que um
            # pacote, para o empacotamento fragmentado (FU-A) entrar como nos videos reais
            low = min(noise, A - 290)                       # abaixo dos bits
            q[(A - low) * L * 3:] = os.urandom(low * L * 3)
            if noise > low:                                 # e acima deles, se pedir mais
                up = min(noise - low, 70)
                q[:up * L * 3] = os.urandom(up * L * 3)
            p.stdin.write(q)
        p.stdin.close()
        if p.wait() != 0:
            raise RuntimeError("FFmpeg failed to generate the marked video")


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
  const sessionReady = %SESSION%, proxyPort = %PROXY%;
  let id;
  if (sessionReady) id = r.id = sessionReady;
  else {
    const s = await api('session', 'video=%VIDEO%');
    if (!s.j || !s.j.ok) return {role, error: 'session: ' + JSON.stringify(s)};
    id = r.id = s.j.id; r.profile = s.j.profile;
  }
  /* com o proxy: o SDP do servidor so com o candidato do proxy, e nenhum candidato nosso vai */
  const viaProxy = sdp => proxyPort ? sdp.split('\r\n').filter(l => !l.startsWith('a=candidate') && !l.startsWith('a=end-of-candidates')).join('\r\n') : sdp;
  /* o unico caminho: o candidato do proxy, depois da descricao remota */
  const candidateProxy = async () => { if (proxyPort) await pc.addIceCandidate({candidate: 'candidate:1 1 udp 2130706431 127.0.0.1 ' + proxyPort + ' typ host', sdpMLineIndex: 0}); };
  const useScript = typeof RTCRtpScriptTransform !== 'undefined';
  r.encodedTransform = useScript ? 'RTCRtpScriptTransform' : 'createEncodedStreams';
  const pc = new RTCPeerConnection(useScript ? {} : {encodedInsertableStreams: true});
  /* CRC32c (Castagnoli) das NALs do quadro codificado, como o crc_nals do servidor */
  const crcCode = `
    const T = new Uint32Array(256);
    for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? (c >>> 1) ^ 0x82F63B78 : c >>> 1; T[i] = c >>> 0; }
    function crc32c(crc, d, a, b) { crc = (~crc) >>> 0; for (let i = a; i < b; i++) crc = T[(crc ^ d[i]) & 255] ^ (crc >>> 8); return (~crc) >>> 0; }
    function nals(d) {
      const start = []; for (let i = 0; i + 2 < d.length; i++) if (d[i] === 0 && d[i + 1] === 0 && d[i + 2] === 1) { start.push(i + 3); i += 2; }
      const out = [];
      for (let k = 0; k < start.length; k++) {
        let end = k + 1 < start.length ? start[k + 1] - 3 : d.length;
        while (end > start[k] && d[end - 1] === 0) end--;
        out.push([start[k], end]);
      }
      return out;
    }
    function crcFrame(buf) { const d = new Uint8Array(buf); let c = 0; const ns = nals(d); for (const [a, b] of ns) c = crc32c(c, d, a, b);
      return [c, ns.length, ns.map(([a, b]) => [d[a] & 31, b - a, crc32c(0, d, a, b).toString(16),
        (d[a] & 31) === 7 ? Array.from(d.subarray(a, b), x => x.toString(16).padStart(2, '0')).join('') : undefined])]; }`;
  const receivedCount = [];
  const note = (ts, buf) => { const [c, n, det] = crcFrame(buf); receivedCount.push([ts, c, n, det]); };
  eval(crcCode);
  const setTransform = rx => {
    if (rx._transformSet) return; rx._transformSet = true;
    if (useScript) {
      const w = new Worker(URL.createObjectURL(new Blob([crcCode + `
        onrtctransform = e => { const t = e.transformer; const rd = t.readable.getReader(), wr = t.writable.getWriter();
          (async () => { for (;;) { const {value: f, done} = await rd.read(); if (done) break;
            const [c, n, det] = crcFrame(f.data); postMessage([f.getMetadata().rtpTimestamp, c, n, det]); await wr.write(f); } })(); };`], {type: 'text/javascript'})));
      w.onmessage = m => receivedCount.push(m.data);
      rx.transform = new RTCRtpScriptTransform(w, {});
    } else {
      const {readable, writable} = rx.createEncodedStreams();
      readable.pipeThrough(new TransformStream({transform(f, c) { note(f.getMetadata().rtpTimestamp, f.data); c.enqueue(f); }})).pipeTo(writable);
    }
  };
  pc.ontrack = ev => {
    setTransform(ev.receiver);
    r.trackTime = ev.track.kind;
    const reader = new MediaStreamTrackProcessor({track: ev.track, maxBufferSize: 90}).readable.getReader();
    let cv = null, ctx = null;
    (async () => {
      for (;;) {
        const {value: f, done} = await reader.read(); if (done) break;
        const w = f.displayWidth, h = f.displayHeight;
        if (!cv || cv.width !== w) { cv = new OffscreenCanvas(w, h); ctx = cv.getContext('2d', {willReadFrequently: true}); }
        ctx.drawImage(f, 0, 0, w, h);
        const px = ctx.getImageData(0, Math.round(h / 2), w, 1).data;
        let num = 0;
        for (let b = 0; b < 12; b++) { const at = Math.round((2 * (16 + b * 24) + 18) * w / 640) * 4; if ((px[at] + px[at + 1] + px[at + 2]) / 3 > 128) num |= 1 << b; }
        shown.push([num, Math.round(performance.now())]);
        r.resolution = w + 'x' + h;
        f.close();
      }
    })();
  };
  const shown = [], objects = new Map();
  let dc = null;
  const openChannel = d => { d.onmessage = e => { try { const o = JSON.parse(e.data); if (o.ts !== undefined) objects.set(o.ts, o); } catch (x) {} }; };
  pc.onicecandidate = e => { if (!proxyPort) api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
  if (role === 'chrome') {
    setTransform(pc.addTransceiver('video', {direction: 'recvonly'}).receiver);
    dc = pc.createDataChannel('channel83'); openChannel(dc);
    const of = await pc.createOffer(); await pc.setLocalDescription(of);
    const a = await api('offer/' + id, of.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'offer refused: ' + JSON.stringify(a.j)};
    await pc.setRemoteDescription({type: 'answer', sdp: viaProxy(a.j.sdp)});
    await candidateProxy();
  } else {
    const o = await api('server-offer/' + id);
    if (!o.j || !o.j.ok) return {role, error: 'offer do server: ' + JSON.stringify(o.j)};
    await pc.setRemoteDescription({type: 'offer', sdp: viaProxy(o.j.sdp)});
    await candidateProxy();
    dc = pc.createDataChannel('channel83'); openChannel(dc);
    const an = await pc.createAnswer(); await pc.setLocalDescription(an);
    const a = await api('answer/' + id, an.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'reply refused: ' + JSON.stringify(a.j)};
  }
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  r.channelOpened = await wait(() => dc.readyState === 'open', 10000);
  if (!r.didConnect) return r;
  await new Promise(z => setTimeout(z, seconds * 1000));
  r.server = (await api('state/' + id)).j;
  const st = await pc.getStats();
  for (const v of st.values()) if (v.type === 'inbound-rtp' && v.kind === 'video')
    r.inbound = {codec: v.codecId, receivedCount: v.framesReceived, decoded: v.framesDecoded, dropped: v.framesDropped, lost: v.packetsLost, congelou: v.freezeCount, nack: v.nackCount, pli: v.pliCount, keyframes: v.keyFramesDecoded};
  /* CRC: cada quadro codificado recebido contra o objeto do mesmo timestamp */
  /* quadro comum: o CRC do quadro inteiro. Quadro-chave: NAL a NAL (o servidor manda o CRC de
     cada uma), todas iguais menos o SPS, que o Chrome reescreve ao receber (o VUI); o SPS fica
     anotado a parte, com os bytes dos dois lados */
  let same = 0, different = 0, noObject = 0, keys = 0, spsRewritten = 0, byCopy = 0; const examples = []; let sps = null;
  for (const [ts, c, n, det0] of receivedCount) {
    /* o quadro-chave leva uma copia de SPS e PPS num pacote proprio (8.5, contra a perda do
       primeiro pacote): o parametro igual a um ja visto no quadro sai da comparacao */
    const det = det0.filter((e, i) => !((e[0] === 7 || e[0] === 8) && det0.slice(0, i).some(x => x[0] === e[0] && x[2] === e[2])));
    const o = objects.get(ts);
    if (!o) { noObject++; continue; }
    let ok;
    if (o.k && o.n) {
      keys++;
      ok = o.n.length === det.length && o.n.every((e, i) => e[0] === det[i][0] && (e[0] === 7 || (e[1] === det[i][1] && parseInt(e[2], 16) === parseInt(det[i][2], 16))));
      /* montado a partir da copia (o primeiro pacote, com AUD/SEI, se perdeu): as fatias iguais e
         SPS e PPS presentes; e o que a copia existe para salvar, contado a parte */
      if (!ok) {
        const vcl = l => l.filter(e => e[0] >= 1 && e[0] <= 5);
        const ve = vcl(o.n), vr = vcl(det);
        if (ve.length && ve.length === vr.length && ve.every((e, i) => e[1] === vr[i][1] && parseInt(e[2], 16) === parseInt(vr[i][2], 16))
            && det.some(e => e[0] === 7) && det.some(e => e[0] === 8)) { ok = true; byCopy++; }
      }
      const i7 = det.findIndex(e => e[0] === 7);
      if (ok && i7 >= 0 && parseInt(o.n[i7][2], 16) !== parseInt(det[i7][2], 16)) { spsRewritten++; if (!sps) sps = {wasSent: o.sps, got: det[i7][3]}; }
    } else ok = parseInt(o.c, 16) === c;
    if (ok) same++; else { different++; if (examples.length < 3) examples.push({ts, crc: c.toString(16), server: o.c, nals: n, key: o.k, got: det, wasSent: o.n}); }
  }
  r.crc = {receivedCount: receivedCount.length, objects: objects.size, same, different, noObject, keys, spsRewritten, byCopy, sps, examples};
  /* numeros mostrados: passo de 1 no ciclo de 240 */
  let jumps = 0, outOfOrder = 0, duplicates = 0; const whereSkipped = [];
  for (let i = 1; i < shown.length; i++) { const d = (shown[i][0] - shown[i - 1][0] + 240) % 240; if (d === 0) duplicates++; else if (d > 120) outOfOrder++; else { jumps += d - 1; if (d > 1 && whereSkipped.length < 6) whereSkipped.push([i, shown[i - 1][0], shown[i][0]]); } }
  const dur = shown.length > 1 ? (shown[shown.length - 1][1] - shown[0][1]) / 1000 : 0;
  r.shown = {frames: shown.length, qps: dur ? Math.round(shown.length / dur * 10) / 10 : 0, jumps, outOfOrder, duplicates,
                 firstOne: shown.length ? shown[0][0] : null, whereSkipped,
                 qpsEnd: shown.length ? Math.round(shown.filter(m => m[1] >= shown[shown.length - 1][1] - 3000).length / 3 * 10) / 10 : 0, laps: shown.filter((m, i) => i && m[0] < shown[i - 1][0]).length};
  pc.close();
  await wait(async () => (await api('state/' + id)).status === 404, 40000);
  await wait(async () => ((await api('state')).j || {}).sessions === 0, 5000);   // the source closes right after the connection
  r.overall = (await api('state')).j;
  return r;
})()
"""


class Proxy(threading.Thread):
    """UDP entre o Chrome (lado c, 127.0.0.1) e o servidor (alvo). Descarta 'perda' (0..1) dos
    pacotes nos dois sentidos entre 'de' e 'ate' segundos depois do primeiro pacote."""

    def __init__(self, target, loss, de_, until):
        super().__init__(daemon=True)
        self.target, self.loss, self.de_, self.until = target, loss, de_, until
        self.c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.c.bind(("127.0.0.1", 0))
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.s.bind(("0.0.0.0", 0))
        self.port = self.c.getsockname()[1]
        self.client = None; self.t0 = None; self.stop_fn = False
        self.ct = {"forward": 0, "lap": 0, "forward_lost": 0, "return_lost": 0}
        self.rnd = random.Random(83)

    def loses(self):
        if self.t0 is None: return False
        t = time.monotonic() - self.t0
        return self.de_ <= t < self.until and self.rnd.random() < self.loss

    def run(self):
        while not self.stop_fn:
            pr, _, _ = select.select([self.c, self.s], [], [], 0.2)
            for sk in pr:
                try:
                    d, de_ = sk.recvfrom(65536)
                except OSError:
                    continue
                if sk is self.c:
                    self.client = de_
                    if self.t0 is None: self.t0 = time.monotonic()
                    self.ct["forward"] += 1
                    if self.loses(): self.ct["forward_lost"] += 1; continue
                    self.s.sendto(d, self.target)
                elif self.client:
                    self.ct["lap"] += 1
                    if self.loses(): self.ct["return_lost"] += 1; continue
                    self.c.sendto(d, self.client)

    def close_fn(self):
        self.stop_fn = True
        self.join(2)
        self.c.close(); self.s.close()


class ProxyWithoutStart(Proxy):
    """Derruba so o primeiro pacote de cada quadro-chave (quadros 0, 60, 120... da midia, contados
    pelo timestamp) do servidor para o Chrome; RTX, RTCP e o resto passam."""

    def run(self):
        self.ct.update({"cut_keys": 0, "frames": 0})
        media_data, frame, ts_q = None, [], None

        def release():
            nonlocal frame
            if frame:
                self.ct["frames"] += 1
                if (self.ct["frames"] - 1) % 60 == 0 and len(frame) >= 2:
                    self.ct["cut_keys"] += 1
                    self.ct.setdefault("cuts", []).append([self.ct["frames"], len(frame), len(frame[0]), round(time.monotonic() - (self.t0 or 0), 2)])
                    frame = frame[1:]
                for x in frame:
                    self.c.sendto(x, self.client)
            frame = []

        while not self.stop_fn:
            pr, _, _ = select.select([self.c, self.s], [], [], 0.2)
            for sk in pr:
                try:
                    d, de_ = sk.recvfrom(65536)
                except OSError:
                    continue
                if sk is self.c:
                    self.client = de_
                    if self.t0 is None: self.t0 = time.monotonic()
                    self.ct["forward"] += 1
                    self.s.sendto(d, self.target)
                    continue
                if not self.client:
                    continue
                self.ct["lap"] += 1
                if not (len(d) >= 12 and 128 <= d[0] < 192 and not (192 <= d[1] <= 223)):   # STUN, DTLS, RTCP
                    self.c.sendto(d, self.client); continue
                ssrc = int.from_bytes(d[8:12], "big")
                if media_data is None: media_data = ssrc
                if ssrc != media_data:                                     # RTX
                    self.c.sendto(d, self.client); continue
                ts = int.from_bytes(d[4:8], "big")
                if ts_q is not None and ts != ts_q: release()
                ts_q = ts
                frame.append(d)
                if d[1] & 0x80: release()                               # marcador: o quadro acabou


def session_with_proxy(loss, de_, until, cls_name=None):
    """Cria a sessao aqui (o proxy precisa do endereco do servidor antes da negociacao)."""
    req = urllib.request.Request("http://127.0.0.1:%d/api/realtime/session" % PORT, data=("video=" + VIDEO).encode(), method="POST")
    with urllib.request.urlopen(req, timeout=10) as x:
        sid = json.loads(x.read().decode("utf-8"))["id"]
    target = None
    for _ in range(30):
        with urllib.request.urlopen("http://127.0.0.1:%d/api/realtime/candidates/%d" % (PORT, sid), timeout=5) as x:
            for c in json.loads(x.read().decode("utf-8")).get("candidates", []):
                p = c.split()
                if len(p) > 5 and p[2].lower() == "udp" and ":" not in p[4]:
                    target = (p[4], int(p[5])); break
        if target: break
        time.sleep(0.1)
    if not target:
        raise RuntimeError("the server did not announce an IPv4 candidate")
    px = (cls_name or Proxy)(target, loss, de_, until)
    px.start()
    return sid, px


def free_port(p):
    s = socket.socket()
    try:
        s.bind(("127.0.0.1", p)); return True
    except OSError:
        return False
    finally:
        s.close()


def wait_server(seconds=30):
    end = time.time() + seconds
    while time.time() < end:
        try:
            with urllib.request.urlopen("http://127.0.0.1:%d/api/realtime/state" % PORT, timeout=2) as r:
                if json.loads(r.read().decode("utf-8")).get("active"):
                    return True
        except OSError:
            pass
        time.sleep(0.3)
    return False


def check_network(r, seconds, px):
    if r.get("error"):
        return [r["error"]]
    if not r.get("didConnect"):
        return ["Chrome did not connect through the proxy"]
    errors_list = []
    c, m, ib = r.get("crc") or {}, r.get("shown") or {}, r.get("inbound") or {}
    if c.get("different", 1) != 0:
        errors_list.append("CRC: %s different frames %s" % (c.get("different"), c.get("examples")))
    if m.get("outOfOrder", 1) or m.get("duplicates", 1):
        errors_list.append("frames out of order or repeated: %s" % json.dumps(m))
    if (m.get("qpsEnd") or 0) < FPS - 3:
        errors_list.append("did not return to %d fps in the final 3 s: %s" % (FPS, m.get("qpsEnd")))
    if (ib.get("pli") or 0) > (seconds + 2) * 5:
        errors_list.append("Chrome asked for %s key frames in %s s (more than 1 every 200 ms)" % (ib.get("pli"), seconds))
    rtp = (r.get("server") or {}).get("rtp") or {}
    if px.ct["forward_lost"] + px.ct["return_lost"] == 0 or not ib.get("nack") or not rtp.get("retransmissions"):
        errors_list.append("the loss did not happen or was not recovered: proxy %s, NACK %s, retransmits %s" % (px.ct, ib.get("nack"), rtp.get("retransmissions")))
    return errors_list


def check_without_start(r, px):
    if r.get("error"):
        return [r["error"]]
    if not r.get("didConnect"):
        return ["Chrome did not connect through the proxy"]
    errors_list = []
    c, m, ib = r.get("crc") or {}, r.get("shown") or {}, r.get("inbound") or {}
    if px.ct.get("cut_keys", 0) < 5:
        errors_list.append("the proxy cut %s key frames (at least 5 expected)" % px.ct.get("cut_keys"))
    if c.get("different", 1) != 0:
        errors_list.append("CRC: %s different frames %s" % (c.get("different"), c.get("examples")))
    received = ib.get("receivedCount") or 0
    if not received or (m.get("frames") or 0) < received - 3 or (m.get("firstOne") or 0) > 3:
        errors_list.append("Chrome showed %s of %s frames (the first: %s): the key frame without the first packet was not accepted" % (
            m.get("frames"), received, m.get("firstOne")))
    if m.get("jumps", 1) or m.get("outOfOrder", 1) or m.get("duplicates", 1):
        errors_list.append("frames skipped, out of order or repeated: %s" % json.dumps(m))
    if (ib.get("pli") or 0) > 2:
        errors_list.append("Chrome asked for %s key frames" % ib.get("pli"))
    return errors_list


def check(r, seconds):
    if r.get("error"):
        return [r["error"]]
    errors_list = []
    if not r.get("didConnect"):
        return ["Chrome did not connect"]
    c = r.get("crc") or {}
    if c.get("different", 1) != 0:
        errors_list.append("CRC: %s frames different from the file %s" % (c.get("different"), c.get("examples")))
    if c.get("same", 0) < (seconds - 2) * FPS:
        errors_list.append("CRC: only %s frames checked in %s s (%s received, %s objects, %s without object)" % (c.get("same"), seconds, c.get("receivedCount"), c.get("objects"), c.get("noObject")))
    m = r.get("shown") or {}
    # em loopback, sem perda: nenhum quadro pulado, nem no comeco (o leitor da pagina tem folga,
    # maxBufferSize; sem ela o MediaStreamTrackProcessor descartava quadros ja decodificados)
    if m.get("outOfOrder", 1) or m.get("duplicates", 1) or m.get("jumps", 1):
        errors_list.append("frames shown: %s" % json.dumps(m))
    ib = r.get("inbound") or {}
    # alguns quadros podem estar no decodificador no instante da medida
    if not ib.get("decoded") or ib.get("decoded") < (ib.get("receivedCount") or 0) - 3 or ib.get("dropped") or ib.get("lost"):
        errors_list.append("Chrome decoder: %s" % json.dumps(ib))
    if not (FPS - 3 <= (m.get("qps") or 0) <= FPS + 3):
        errors_list.append("frames shown at %s fps (expected %d)" % (m.get("qps"), FPS))
    if m.get("laps", 0) < 1:
        errors_list.append("the video did not wrap to the start in %s s" % seconds)
    v = ((r.get("server") or {}).get("video")) or {}
    if v.get("failures", 1) != 0 or v.get("frames", 0) < (seconds - 1) * FPS:
        errors_list.append("server: %s" % json.dumps(v))
    if r.get("resolution") != "%dx%d" % (L, A):
        errors_list.append("resolution %s" % r.get("resolution"))
    g = r.get("overall") or {}
    if g.get("sessions") != 0 or g.get("liveConnections") != 0:
        errors_list.append("after closing: %s" % json.dumps(g))
    return errors_list


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--role", choices=("chrome", "server"))
    ap.add_argument("--seconds", type=int, default=10)
    ap.add_argument("--browser")
    ap.add_argument("--noise", type=int, default=60, help="noise rows, bottom and then top (60: ~4 Mbit/s; 140: ~9)")
    ap.add_argument("--loss", type=float, default=0, help="run through the proxy with this loss in %%, from 4 to 10 s")
    ap.add_argument("--cut-key-start", action="store_true", help="the proxy drops the first packet of each key frame")
    a = ap.parse_args()
    if a.cut_key_start and not a.loss:
        a.loss = 0.001                                       # vai pelo proxy (a perda aleatoria fica sem efeito)
    if a.loss and a.seconds < 14:
        a.seconds = 14
    if not find_browser(a.browser):
        print("browser not found")
        return 77
    if not os.path.isfile(SERVER):
        print("missing %s (build appservertester in Release)" % SERVER)
        return 1
    if not free_port(PORT):
        print("port %d is already in use (an appservertester open?)" % PORT)
        return 1
    os.makedirs(RES, exist_ok=True)
    shutil.rmtree(LIBRARY, ignore_errors=True)
    generate_video(os.path.join(LIBRARY, VIDEO, "source.mp4"), noise=min(max(a.noise, 0), 140))
    generate_video(os.path.join(LIBRARY, VIDEO_B, "source.mp4"), bframes=2)
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime83-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    failures = []
    try:
        if not wait_server():
            print("appservertester did not answer on /api/realtime/state")
            return 1
        # o video com quadros B e recusado, com o motivo
        req = urllib.request.Request("http://127.0.0.1:%d/api/realtime/session" % PORT, data=("video=" + VIDEO_B).encode(), method="POST")
        try:
            with urllib.request.urlopen(req, timeout=10) as x:
                st, body = x.status, x.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as e:
            st, body = e.code, e.read().decode("utf-8", "replace")
        # desde a 8.4 ele nao e recusado: vai recodificado (modo vivo); o resto da 8.4 confere
        try:
            jb = json.loads(body)
        except ValueError:
            jb = {}
        live = st == 200 and jb.get("mode") == "live"
        print("video with B frames: %s (%d %s)" % ("vai recodificado" if live else "DID NOT GO LIVE", st, body[:160]), flush=True)
        if not live:
            failures.append("the video with B frames did not open re-encoded: %d %s" % (st, body[:200]))
        elif jb.get("id"):
            urllib.request.urlopen(urllib.request.Request("http://127.0.0.1:%d/api/realtime/close/%d" % (PORT, jb["id"]), data=b"", method="POST"), timeout=10).close()
        # 8.4: abrir e fechar sessao ao vivo, abrindo outra logo depois. O laco do servidor lia o
        # relogio uma vez por volta; a sessao criada durante o fechamento da anterior ficava com
        # criada_us > agora, a subtracao sem sinal dava a volta e ela morria como "sem uso" (404).
        # Antes da correcao: 7 de 15 mortas
        dead = 0
        for _ in range(12):
            ids = []
            for v in (VIDEO_B, VIDEO):
                rq = urllib.request.Request("http://127.0.0.1:%d/api/realtime/session" % PORT, data=("video=" + v).encode(), method="POST")
                with urllib.request.urlopen(rq, timeout=10) as x:
                    ids.append(json.loads(x.read().decode("utf-8"))["id"])
                try:
                    urllib.request.urlopen("http://127.0.0.1:%d/api/realtime/candidates/%d" % (PORT, ids[-1]), timeout=5).close()
                except urllib.error.HTTPError:
                    dead += 1
                    ids.pop()
                    break
                if v == VIDEO_B:
                    urllib.request.urlopen(urllib.request.Request("http://127.0.0.1:%d/api/realtime/close/%d" % (PORT, ids.pop()), data=b"", method="POST"), timeout=10).close()
            for i in ids:
                urllib.request.urlopen(urllib.request.Request("http://127.0.0.1:%d/api/realtime/close/%d" % (PORT, i), data=b"", method="POST"), timeout=10).close()
        print("sessions created right after closing a live one: %d of 24 died" % dead, flush=True)
        if dead:
            failures.append("%d session(s) died right after being created (server loop clock?)" % dead)
        time.sleep(0.5)   # o laco solta as vagas
        for role in ([a.role] if a.role else ["chrome", "server"]):
            px, sid = None, 0
            if a.loss:
                sid, px = session_with_proxy(0.0 if a.cut_key_start else a.loss / 100.0, 4.0, 10.0,
                                           ProxyWithoutStart if a.cut_key_start else None)
            js = (JS.replace("%ROLE%", json.dumps(role)).replace("%SECONDS%", str(a.seconds)).replace("%VIDEO%", VIDEO)
                    .replace("%SESSION%", str(sid)).replace("%PROXY%", str(px.port if px else 0)))
            try:
                # loopback: o proxy da rede ruim fica em 127.0.0.1 (o Chrome so usa loopback com essa opcao)
                with Browser(a.browser, extras=["--allow-loopback-in-peer-connection"], url="http://127.0.0.1:%d/" % PORT) as nav:
                    r = nav.cdp.js(js)
                    r = r if isinstance(r, dict) else {"role": role, "error": "result: %r" % (r,)}
                    r["console"] = nav.cdp.errors_list()[:5]
            except (Failure, OSError) as e:
                r = {"role": role, "error": str(e)}
            if px:
                px.close_fn()
                r["proxy"] = px.ct
            name = "realtime83-%s%s.json" % (role, "-without-begin-da-key" if a.cut_key_start else "-loss%g" % a.loss if a.loss else "")
            with open(os.path.join(RES, name), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False, indent=1)
            errors_list = check_without_start(r, px) if a.cut_key_start else check_network(r, a.seconds, px) if px else check(r, a.seconds)
            c, m = r.get("crc") or {}, r.get("shown") or {}
            ib = r.get("inbound") or {}
            print("role %-6s %s%s  CRC %s/%s equal (%s through the copy), shown %s at %s fps (end %s, skips %s), NACK %s, PLI %s, proxy %s" % (
                role, "OK" if not errors_list else "FAILED", " loss %g%%" % a.loss if a.loss else "", c.get("same"), c.get("receivedCount"), c.get("byCopy"),
                m.get("frames"), m.get("qps"), m.get("qpsEnd"), m.get("jumps"), ib.get("nack"), ib.get("pli"), r.get("proxy")), flush=True)
            failures += ["%s: %s" % (role, e) for e in errors_list]
    finally:
        srv.terminate()
        try:
            srv.wait(15)
        except subprocess.TimeoutExpired:
            srv.kill()
        log.close()
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
