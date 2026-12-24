#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.5: navegador -> servidor, gravado pelo MediaGateway. O Chrome manda a camera falsa (um
#  Y4M 640x360 a 30 qps com o numero de cada quadro desenhado em 12 bits, ciclo de 150) para o
#  appservertester ("record=<nome>" no /api/realtime), que grava sem recodificar (frag_recording) numa
#  biblioteca propria (REALTIME_VIDEO_LIBRARY). Confere, em cada rodada:
#   - sem recodificar: um Encoded Transform no REMETENTE anota o CRC32c das NALs de video (tipos 1
#     a 5) de cada quadro que o Chrome mandou; o script le as amostras do MP4 (ou dos segmentos do
#     HLS) e a sequencia de CRCs tem de ser a mesma, quadro a quadro, na mesma ordem;
#   - tocavel: o FFmpeg decodifica o arquivo inteiro sem erro, na resolucao mandada, e o numero de
#     cada quadro decodificado anda para frente (o que o Chrome nao codificou falta dos dois lados);
#   - o servidor conta o mesmo que o arquivo tem (gravados) e nada antes do primeiro quadro-chave.
#  Rodadas: mp4 nos dois papeis de oferta (e o gravado abre como video da biblioteca, pela 8.3);
#  hls (segmentos de 2 s: cada um comeca num quadro-chave que o servidor pediu, nenhum passa de
#  2,6 s); perda (10% dos pacotes descartados nos dois sentidos de 3 a 9 s por um proxy UDP entre
#  o Chrome e o servidor: o NACK recupera; o que nao se recuperar falta, mas o que esta gravado e igual ao mandado,
#  em ordem, e decodifica).
#  Audio (8.6): o Chrome tambem manda o microfone falso (um WAV de 5 s, o ciclo da camera, com um
#  bipe de 100 ms a 1 kHz no comeco -- junto do quadro 0). O servidor grava o Opus como AAC na linha
#  do tempo do video. Confere: o arquivo tem uma faixa AAC que o FFmpeg decodifica sem erro, com a
#  duracao do video (+-0,5 s); o servidor gravou audio sem erro de decodificacao; e cada bipe cai
#  junto do quadro 0 da mesma volta, com o mesmo desvio em todas (a diferenca entre o maior e o menor
#  desvio ate 40 ms: o audio nao escorrega do video). O desvio absoluto e so mostrado: o Chrome abre
#  a camera e o microfone falsos em instantes um pouco diferentes.
#  uso: python realtime85.py [--round mp4|hls|perda] [--seconds 10]   (77 sem navegador)

import argparse, json, os, shutil, struct, subprocess, sys, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import ffmpeg_media                                          # noqa: E402
import realtime83                                              # noqa: E402  (Proxy, porta_livre, espera_servidor)

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
LIBRARY = os.path.join(RES, "realtime85-library")
CAMERA = os.path.join(RES, "realtime85-camera.y4m")
MICROPHONE = os.path.join(RES, "realtime85-microfone.wav")
L, A, FRAMES, FPS = 640, 360, 150, 30


def generate_microphone():
    # 5 s (o ciclo de 150 quadros a 30 qps), 48 kHz mono, bipe de 100 ms a 1 kHz no comeco
    if os.path.exists(MICROPHONE):
        return
    import math, wave
    hz, n = 48000, 48000 * 5
    samples = bytearray()
    for i in range(n):
        v = int(16000 * math.sin(2 * math.pi * 1000 * i / hz)) if i < hz // 10 else 0
        samples += struct.pack("<h", v)
    with wave.open(MICROPHONE + ".tmp", "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(hz); w.writeframes(bytes(samples))
    os.replace(MICROPHONE + ".tmp", MICROPHONE)


def generate_camera():
    if os.path.exists(CAMERA):
        return
    ff, _ = ffmpeg_media.find()
    if not ff:
        raise RuntimeError("no FFmpeg")
    cmd = [ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pixel_format", "rgb24",
           "-video_size", "%dx%d" % (L, A), "-framerate", str(FPS), "-i", "pipe:0", "-pix_fmt", "yuv420p",
           "-f", "yuv4mpegpipe", CAMERA + ".tmp"]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE) as p:
        for n in range(FRAMES):
            background = bytes([40, 40, 40]) * L
            bits = bytearray(background)
            for bit in range(12):
                color = b"\xff\xff\xff" if n & (1 << bit) else b"\x00\x00\x00"
                x0 = 2 * (16 + bit * 24)
                bits[x0 * 3:(x0 + 36) * 3] = color * 36
            q = bytearray()
            for y in range(A):
                q += bits if 70 <= y < 290 else background
            # faixa que anda (comprime, mas o quadro-chave passa de um pacote: FU-A). Ruido
            # aleatorio aqui faria o Chrome baixar a taxa de quadros (~250 kbit por quadro)
            track = bytes(((x * 3 + n * 11) & 255) for x in range(L))
            for y in range(A - 50, A):
                q[y * L * 3:(y + 1) * L * 3] = bytes(v for v in track for _ in range(3))
            p.stdin.write(q)
        p.stdin.close()
        if p.wait() != 0:
            raise RuntimeError("FFmpeg failed to generate the camera")
    os.replace(CAMERA + ".tmp", CAMERA)


JS = r"""
(async () => {
  const role = %ROLE%, seconds = %SECONDS%, sessionReady = %SESSION%, proxyPort = %PROXY%;
  const r = {role};
  const api = async (route, body) => {
    const o = {method: body === undefined ? 'GET' : 'POST'};
    if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o);
    return {status: x.status, j: await x.json().catch(() => null)};
  };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 50)); } return false; };
  let id;
  if (sessionReady) id = r.id = sessionReady;
  else {
    const s = await api('session', %BODY%);
    if (!s.j || !s.j.ok) return {role, error: 'session: ' + JSON.stringify(s)};
    id = r.id = s.j.id;
  }
  const viaProxy = sdp => proxyPort ? sdp.split('\r\n').filter(l => !l.startsWith('a=candidate') && !l.startsWith('a=end-of-candidates')).join('\r\n') : sdp;
  const candidateProxy = async () => { if (proxyPort) await pc.addIceCandidate({candidate: 'candidate:1 1 udp 2130706431 127.0.0.1 ' + proxyPort + ' typ host', sdpMLineIndex: 0}); };
  const cam = await navigator.mediaDevices.getUserMedia({video: {width: 640, height: 360, frameRate: 30}, audio: {echoCancellation: false, noiseSuppression: false, autoGainControl: false}});
  const trackTime = cam.getVideoTracks()[0];
  const mic = cam.getAudioTracks()[0];   /* 8.6 */
  const pc = new RTCPeerConnection({encodedInsertableStreams: true});
  /* CRC32c das NALs de video (1 a 5) de cada quadro mandado: o que tem de estar no arquivo */
  const crcCode = `
    const T = new Uint32Array(256);
    for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? (c >>> 1) ^ 0x82F63B78 : c >>> 1; T[i] = c >>> 0; }
    function crc32c(crc, d, a, b) { crc = (~crc) >>> 0; for (let i = a; i < b; i++) crc = T[(crc ^ d[i]) & 255] ^ (crc >>> 8); return (~crc) >>> 0; }
    function vcl(buf) {
      const d = new Uint8Array(buf); const start = [];
      for (let i = 0; i + 2 < d.length; i++) if (d[i] === 0 && d[i + 1] === 0 && d[i + 2] === 1) { start.push(i + 3); i += 2; }
      let c = 0, n = 0, key = 0;
      for (let k = 0; k < start.length; k++) {
        let end = k + 1 < start.length ? start[k + 1] - 3 : d.length;
        while (end > start[k] && d[end - 1] === 0) end--;
        const t = d[start[k]] & 31;
        if (t >= 1 && t <= 5) { c = crc32c(c, d, start[k], end); n++; if (t === 5) key = 1; }
      }
      return [c, n, key];
    }`;
  eval(crcCode);
  const sentCount = [];
  /* o remetente: anota cada quadro mandado; resolucao fixa (a gravacao para se o SPS mudar) */
  const prepare = async tx => {
    const {readable, writable} = tx.sender.createEncodedStreams();
    readable.pipeThrough(new TransformStream({transform(f, c) { const [crc, n, key] = vcl(f.data); sentCount.push([f.getMetadata().rtpTimestamp, crc, n, key, f.data.byteLength]); c.enqueue(f); }})).pipeTo(writable);
    const pr = tx.sender.getParameters(); pr.degradationPreference = 'maintain-resolution'; await tx.sender.setParameters(pr).catch(e => r.parameters = String(e));
  };
  /* com encodedInsertableStreams, um remetente so manda depois de createEncodedStreams: o audio passa direto */
  const passAudio = tx => { const {readable, writable} = tx.sender.createEncodedStreams(); readable.pipeTo(writable); };
  pc.onicecandidate = e => { if (!proxyPort) api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
  if (role === 'chrome') {
    const tx = pc.addTransceiver(trackTime, {direction: 'sendonly'});
    /* H.264 primeiro: e o que se grava sem recodificar */
    const caps = RTCRtpSender.getCapabilities('video').codecs;
    const h264 = caps.filter(c => c.mimeType === 'video/H264' && /packetization-mode=1/.test(c.sdpFmtpLine || ''));
    if (tx.setCodecPreferences && h264.length) tx.setCodecPreferences([...h264, ...caps.filter(c => c.mimeType !== 'video/H264')]);
    await prepare(tx);
    if (mic) passAudio(pc.addTransceiver(mic, {direction: 'sendonly'}));
    const of = await pc.createOffer(); await pc.setLocalDescription(of);
    const a = await api('offer/' + id, of.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'offer refused: ' + JSON.stringify(a.j)};
    r.reply = a.j.sdp; r.offer = of.sdp;
    await pc.setRemoteDescription({type: 'answer', sdp: viaProxy(a.j.sdp)});
    await candidateProxy();
  } else {
    const o = await api('server-offer/' + id);
    if (!o.j || !o.j.ok) return {role, error: 'offer do server: ' + JSON.stringify(o.j)};
    await pc.setRemoteDescription({type: 'offer', sdp: viaProxy(o.j.sdp)});
    await candidateProxy();
    /* o servidor oferece uma trilha que so recebe: a nossa e a da oferta (o mid dela) */
    const tx = pc.getTransceivers().find(t => t.mid !== null && t.receiver.track.kind === 'video');
    if (!tx) return {role, error: 'a offer do server no has video'};
    tx.direction = 'sendonly';
    await tx.sender.replaceTrack(trackTime);
    await prepare(tx);
    const ta = pc.getTransceivers().find(t => t.mid !== null && t.receiver.track.kind === 'audio');
    if (ta && mic) { ta.direction = 'sendonly'; await ta.sender.replaceTrack(mic); passAudio(ta); }
    r.audioInOffer = !!ta;
    const an = await pc.createAnswer(); await pc.setLocalDescription(an);
    const a = await api('answer/' + id, an.sdp);
    if (!a.j || !a.j.ok) return {role, error: 'reply refused: ' + JSON.stringify(a.j)};
  }
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  if (!r.didConnect) return r;
  await new Promise(z => setTimeout(z, seconds * 1000));
  /* para de mandar, espera o que esta a caminho chegar, e so entao olha o servidor */
  trackTime.enabled = false; trackTime.stop();
  if (mic) { mic.enabled = false; mic.stop(); }
  await new Promise(z => setTimeout(z, 1500));
  r.server = (await api('state/' + id)).j;
  const st = await pc.getStats();
  for (const v of st.values()) {
    if (v.type === 'outbound-rtp' && v.kind === 'video')
      r.outbound = {codec: v.codecId, encoded: v.framesEncoded, sentCount: v.framesSent, keys: v.keyFramesEncoded, width: v.frameWidth, height: v.frameHeight,
                    limitation: v.qualityLimitationReason, pli: v.pliCount, nack: v.nackCount, retransmits: v.retransmittedPacketsSent, encoder: v.encoderImplementation};
    if (v.type === 'codec' && /H264/i.test(v.mimeType || '')) r.codecSdp = v.sdpFmtpLine;
    if (v.type === 'outbound-rtp' && v.kind === 'audio') r.outboundAudio = {packets: v.packetsSent, bytes: v.bytesSent};
  }
  r.sentCount = sentCount;
  pc.close();
  const t0 = performance.now();
  r.closeStatus = (await api('close/' + id, '')).status;
  r.closeMs = Math.round(performance.now() - t0);
  /* o fecha pode chegar depois do pc.close() ja ter fechado a sessao (404); o resultado vale
     quando a gravacao aparece na lista do servidor (fechada e publicada, ou nao) */
  r.listed = await wait(async () => { r.overall = (await api('state')).j; return ((r.overall || {}).recordings || []).some(g => g.name === %NAME%); }, 30000);
  r.untilListedMs = Math.round(performance.now() - t0);
  return r;
})()
"""


# ---- leitura das amostras do arquivo gravado (MP4 de arquivo unico e fMP4 do HLS) ----------------

def crc32c(crc, d):
    crc ^= 0xFFFFFFFF
    t = crc32c.T
    for b in d:
        crc = t[(crc ^ b) & 255] ^ (crc >> 8)
    return crc ^ 0xFFFFFFFF


crc32c.T = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ 0x82F63B78 if _c & 1 else _c >> 1
    crc32c.T.append(_c)


def boxes(d, a, b):
    while a + 8 <= b:
        n, t = struct.unpack(">I4s", d[a:a + 8])
        h = 8
        if n == 1:
            n = struct.unpack(">Q", d[a + 8:a + 16])[0]; h = 16
        elif n == 0:
            n = b - a
        if n < h or a + n > b:
            return
        yield t.decode("latin-1"), a + h, a + n
        a += n


def find(d, a, b, *path):
    for t, x, y in boxes(d, a, b):
        if t == path[0]:
            return (x, y) if len(path) == 1 else find(d, x, y, *path[1:])
    return None


def vcl_sample(s):
    """CRC32c das NALs 1 a 5 de uma amostra com prefixo de 4 bytes; (crc, n, chave)."""
    c, n, key, i = 0, 0, 0, 0
    while i + 4 <= len(s):
        k = struct.unpack(">I", s[i:i + 4])[0]
        nal = s[i + 4:i + 4 + k]
        i += 4 + k
        if nal and 1 <= (nal[0] & 31) <= 5:
            c = crc32c(c, nal); n += 1; key |= (nal[0] & 31) == 5
    return c, n, int(key)


def mp4_samples(arq):
    d = open(arq, "rb").read()
    moov = find(d, 0, len(d), "moov")
    st = find(d, moov[0], moov[1], "trak", "mdia", "minf", "stbl")
    def box(name):
        return find(d, st[0], st[1], name)
    x, _ = box("stsz")
    fixed_size, n = struct.unpack(">II", d[x + 4:x + 12])
    sizes_list = [fixed_size] * n if fixed_size else list(struct.unpack(">%dI" % n, d[x + 12:x + 12 + 4 * n]))
    co = box("stco")
    if co:
        k = struct.unpack(">I", d[co[0] + 4:co[0] + 8])[0]; offs = list(struct.unpack(">%dI" % k, d[co[0] + 8:co[0] + 8 + 4 * k]))
    else:
        co = box("co64"); k = struct.unpack(">I", d[co[0] + 4:co[0] + 8])[0]; offs = list(struct.unpack(">%dQ" % k, d[co[0] + 8:co[0] + 8 + 8 * k]))
    sc = box("stsc")
    k = struct.unpack(">I", d[sc[0] + 4:sc[0] + 8])[0]
    ent = [struct.unpack(">III", d[sc[0] + 8 + 12 * i:sc[0] + 20 + 12 * i]) for i in range(k)]
    out, s = [], 0
    for ci, off in enumerate(offs):
        by_ = next((e[1] for e in reversed(ent) if e[0] <= ci + 1), 1)
        for _ in range(by_):
            if s >= n:
                break
            out.append(vcl_sample(d[off:off + sizes_list[s]])); off += sizes_list[s]; s += 1
    return out


def fmp4_samples(seg):
    d = open(seg, "rb").read()
    out, first_one = [], True
    for t, x, y in boxes(d, 0, len(d)):
        if t != "moof":
            continue
        traf = find(d, x, y, "traf")
        tr = find(d, traf[0], traf[1], "trun")
        flags = struct.unpack(">I", d[tr[0]:tr[0] + 4])[0] & 0xFFFFFF
        n = struct.unpack(">I", d[tr[0] + 4:tr[0] + 8])[0]
        p = tr[0] + 8
        data = struct.unpack(">i", d[p:p + 4])[0] if flags & 1 else 0
        p += 4 if flags & 1 else 0
        p += 4 if flags & 4 else 0
        sizes_list = []
        for _ in range(n):
            p += 4 if flags & 0x100 else 0
            sizes_list.append(struct.unpack(">I", d[p:p + 4])[0] if flags & 0x200 else 0); p += 4 if flags & 0x200 else 0
            p += 4 if flags & 0x400 else 0
            p += 4 if flags & 0x800 else 0
        off = x - 8 + data
        for k in sizes_list:
            out.append(vcl_sample(d[off:off + k])); off += k
        first_one = False
    return out


def numbers(arq):
    """Numero de cada quadro decodificado pelo FFmpeg (cinza, na resolucao do arquivo)."""
    ff, fp = ffmpeg_media.find()
    p = subprocess.run([fp, "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=width,height", "-of", "json", arq], capture_output=True, text=True)
    s = json.loads(p.stdout or "{}").get("streams", [{}])[0]
    w, h = s.get("width"), s.get("height")
    if not w:
        return [], 0, 0
    raw = subprocess.run([ff, "-v", "error", "-i", arq, "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "gray", "-"], capture_output=True).stdout
    nums = []
    for i in range(len(raw) // (w * h)):
        q = raw[i * w * h:(i + 1) * w * h]
        y = 180 * h // A
        n = 0
        for b in range(12):
            if q[y * w + (2 * (16 + b * 24) + 18) * w // L] > 128:
                n |= 1 << b
        nums.append(n)
    return nums, w, h


# ---- uma rodada ------------------------------------------------------------------------------------

def api(route, body=None):
    rq = urllib.request.Request("http://127.0.0.1:%d/api/realtime/%s" % (PORT, route), data=body.encode() if body is not None else None,
                                method="POST" if body is not None else "GET")
    try:
        with urllib.request.urlopen(rq, timeout=10) as x:
            return x.status, json.loads(x.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8") or "{}")


def session_with_proxy(body, loss, de_, until):
    st, j = api("session", body)
    if st != 200:
        raise RuntimeError("session: %d %s" % (st, j))
    target = None
    for _ in range(30):
        st, c = api("candidates/%d" % j["id"])
        for line in c.get("candidates", []):
            p = line.split()
            if len(p) > 5 and p[2].lower() == "udp" and ":" not in p[4]:
                target = (p[4], int(p[5])); break
        if target:
            break
        time.sleep(0.1)
    if not target:
        raise RuntimeError("the server did not announce an IPv4 candidate")
    px = realtime83.Proxy(target, loss, de_, until)                 # nos dois sentidos (o RTCP tambem se perde)
    px.start()
    return j["id"], px


def run_(browser_exe, role, name, fmt_name, seconds, loss=0.0):
    body = "record=%s&format=%s%s" % (name, fmt_name, "&segment=2000" if fmt_name == "hls" else "")
    sid, px = 0, None
    if loss:
        sid, px = session_with_proxy(body, loss, 3.0, 9.0)
    js = (JS.replace("%ROLE%", json.dumps(role)).replace("%NAME%", json.dumps(name)).replace("%SECONDS%", str(seconds)).replace("%BODY%", json.dumps(body))
            .replace("%SESSION%", str(sid)).replace("%PROXY%", str(px.port if px else 0)))
    try:
        with Browser(browser_exe, camera_y4m=CAMERA, microphone_wav=MICROPHONE, extras=["--allow-loopback-in-peer-connection"], url="http://127.0.0.1:%d/" % PORT) as nav:
            r = nav.cdp.js(js)
            r = r if isinstance(r, dict) else {"role": role, "error": "result: %r" % (r,)}
            r["console"] = nav.cdp.errors_list()[:5]
    except (Failure, OSError) as e:
        r = {"role": role, "error": str(e)}
    if px:
        px.close_fn()
        r["proxy"] = px.ct
    return r


def check(r, name, fmt_name, loss):
    errors_list = []
    if r.get("error") or not r.get("didConnect"):
        return ["did not run: %s" % (r.get("error") or "did not connect")], {}
    sent_one = r.get("sentCount") or []
    grav = next((g for g in (r.get("overall") or {}).get("recordings", []) if g.get("name") == name), None)
    res = {"sentCount": len(sent_one), "keysSent": sum(m[3] for m in sent_one), "outbound": r.get("outbound"), "recording": grav}
    if not grav:
        return ["the server did not list the recording %s" % name], res
    if not grav.get("published"):
        errors_list.append("the recording was not published: %s" % json.dumps(grav))
    folder = os.path.join(LIBRARY, name)
    if fmt_name == "mp4":
        arq = os.path.join(folder, "source.mp4")
        if not os.path.exists(arq):
            return errors_list + ["without %s" % arq], res
        am = mp4_samples(arq)
        play = arq
    else:
        hls = os.path.join(folder, "hls")
        items_list = open(os.path.join(hls, "video.m3u8"), encoding="utf-8").read().splitlines()
        segs = [l for l in items_list if l and not l.startswith("#")]
        durs = [float(l[8:].split(",")[0]) for l in items_list if l.startswith("#EXTINF:")]
        am, starts_with_key = [], []
        for s in segs:
            a = fmp4_samples(os.path.join(hls, s))
            starts_with_key.append(bool(a and a[0][2]))
            am += a
        res["segments"] = {"n": len(segs), "durations": durs, "startWithKey": sum(starts_with_key)}
        if len(segs) < 3 or not all(starts_with_key):
            errors_list.append("segments: %d, start with a key frame %d" % (len(segs), sum(starts_with_key)))
        if any(d > 2.6 for d in durs[:-1]):
            errors_list.append("segment longer than 2.6 s (did the key frame request not arrive in time?): %s" % durs)
        if grav.get("keyframeRequests", 0) < len(segs) - 1:
            errors_list.append("%s key frame requests for %d segments" % (grav.get("keyframeRequests"), len(segs)))
        play = os.path.join(hls, "master.m3u8")
    # sem recodificar: cada quadro gravado e um quadro mandado, igual, na mesma ordem
    env = [(m[1], m[2], m[3]) for m in sent_one]
    gr = [(c, n, k) for c, n, k in am]
    res["samples"] = len(gr)
    if loss:
        j, remaining = 0, 0
        for g in gr:
            while j < len(env) and env[j] != g:
                j += 1; remaining += 1
            if j == len(env):
                errors_list.append("a recorded frame is none of those sent (or came out of order): %s" % (g,)); break
            j += 1
        res["missing"] = remaining + (len(env) - j)
        if len(gr) < 0.9 * len(env):
            errors_list.append("with %g%% of loss, recorded %d of %d sent" % (loss * 100, len(gr), len(env)))
    else:
        if gr != env:
            dif = next((i for i, (a, b) in enumerate(zip(gr, env)) if a != b), min(len(gr), len(env)))
            errors_list.append("the recorded frames are not those sent: %d recorded, %d sent, the first different is %d (%s / %s)" % (
                len(gr), len(env), dif, gr[dif] if dif < len(gr) else None, env[dif] if dif < len(env) else None))
    if grav.get("recorded") != len(gr):
        errors_list.append("the server says %s recorded and the file has %d" % (grav.get("recorded"), len(gr)))
    if grav.get("beforeKeyframe") or grav.get("outOfOrder") or grav.get("stoppedByParameters"):
        errors_list.append("descartes: %s" % json.dumps(grav))
    # tocavel: o FFmpeg decodifica tudo; os numeros andam para frente
    cf = ffmpeg_media.check(play)
    nums, w, h = numbers(play)
    backwards = sum(1 for a, b in zip(nums, nums[1:]) if not 0 < (b - a) % FRAMES < FRAMES // 2 and not (a == b == 0))
    skipped_ones = sum(max(0, (b - a) % FRAMES - 1) for a, b in zip(nums, nums[1:]))
    res["ffmpeg"] = {"frames": cf.get("frames"), "resolution": "%sx%s" % (w, h), "errors": cf.get("errors")[:200] if cf.get("errors") else "",
                     "backwards": backwards, "skipped": skipped_ones, "first": nums[:4]}
    if cf.get("errors"):
        errors_list.append("o FFmpeg acusou: %s" % cf["errors"][:300])
    if cf.get("frames") != len(gr) or len(nums) != len(gr):
        errors_list.append("FFmpeg decoded %s frames (%d read) of %d recorded" % (cf.get("frames"), len(nums), len(gr)))
    if (w, h) != (L, A):
        errors_list.append("resolution %sx%s (sent %dx%d)" % (w, h, L, A))
    if backwards:
        errors_list.append("%d frames with a number going backwards" % backwards)
    if not loss and skipped_ones > len(gr) // 10:
        errors_list.append("%d frames skipped of %d (did Chrome stop encoding?): %s" % (skipped_ones, len(gr), r.get("outbound")))
    errors_list += check_audio(play, grav, r, res, loss)
    return errors_list, res


def check_audio(play, grav, r, res, loss):
    # 8.6: a faixa AAC, a duracao, os contadores do servidor e os bipes junto do quadro 0
    errors_list = []
    ff, fp = ffmpeg_media.find()
    pr = subprocess.run([fp, "-v", "error", "-show_entries", "stream=codec_type,codec_name,sample_rate,channels:format=duration",
                         "-of", "json", play], capture_output=True, text=True)
    info = json.loads(pr.stdout or "{}")
    aud = [x for x in info.get("streams", []) if x.get("codec_type") == "audio"]
    res["audio"] = {"track": aud[0] if aud else None, "server": {k: grav.get(k) for k in ("audioReceived", "audioRecorded", "audioWithoutReference", "audioLate", "audioErrors", "audioSilenceMs", "audioDurationMs")},
                    "chrome": r.get("outboundAudio")}
    if not aud or aud[0].get("codec_name") != "aac":
        return ["the recording has no AAC track: %s" % json.dumps(info.get("streams"))]
    if not grav.get("audioRecorded") or grav.get("audioErrors"):
        errors_list.append("the server recorded %s AAC packets, %s decode errors" % (grav.get("audioRecorded"), grav.get("audioErrors")))
    # o audio de antes do primeiro SR espera e entra pelo timestamp: quase nada sem relogio, e sem
    # perda de rede nada de silencio longo (antes os primeiros ~2 s saiam mudos)
    rec = grav.get("audioReceived") or 0
    if rec and (grav.get("audioWithoutReference") or 0) > rec * 0.02:
        errors_list.append("%s of %s audio packets discarded without a clock" % (grav.get("audioWithoutReference"), rec))
    if not loss and (grav.get("audioSilenceMs") or 0) > 300:
        errors_list.append("%s ms of silence in the recorded audio without network loss" % grav.get("audioSilenceMs"))
    vd, ad = (grav.get("durationMs") or 0) / 1000.0, (grav.get("audioDurationMs") or 0) / 1000.0
    if abs(vd - ad) > 0.5:
        errors_list.append("the audio has %.2f s and the video %.2f s" % (ad, vd))
    # PCM do audio gravado (mono 48 kHz) e o inicio de cada bipe
    # HLS: o audio pela playlist dele (pelo master o FFmpeg sonda o video junto e reclama de um NAL na
    # sondagem, embora o video decodifique limpo pela playlist dele e pelo master)
    source_a = os.path.join(os.path.dirname(play), "audio.m3u8") if play.endswith(".m3u8") else play
    pcm = subprocess.run([ff, "-v", "error", "-i", source_a, "-map", "0:a:0", "-ac", "1", "-ar", "48000", "-f", "s16le", "-"], capture_output=True)
    if pcm.returncode or pcm.stderr.strip():
        errors_list.append("FFmpeg did not decode the audio: %s" % pcm.stderr[:200])
    a = struct.unpack("<%dh" % (len(pcm.stdout) // 2), pcm.stdout[:len(pcm.stdout) // 2 * 2])
    beeps_list, i, J = [], 0, 240                                       # janelas de 5 ms
    while i + J <= len(a):
        e = sum(abs(x) for x in a[i:i + J]) / J
        if e > 2000:
            beeps_list.append(i / 48000.0); i += 48000                  # um bipe por volta
        else:
            i += J
    # tempo de cada quadro 0 (a volta da camera) pelo PTS do FFmpeg
    pts = subprocess.run([fp, "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=pts_time", "-of", "csv=p=0", play], capture_output=True, text=True).stdout.split()
    nums = numbers(play)[0]
    zeros = [float(t) for t, n in zip(pts, nums) if n == 0 and t not in ("", "N/A")]
    zeros = [z for k, z in enumerate(zeros) if k == 0 or z - zeros[k - 1] > 1.0]
    deviations = []
    for b in beeps_list:
        z = min(zeros, key=lambda z: abs(z - b)) if zeros else None
        if z is not None and abs(b - z) < 1.0:
            deviations.append(round((b - z) * 1000, 1))
    res["audio"].update({"beeps": len(beeps_list), "videoLaps": len(zeros), "offsets_ms": deviations})
    if not loss:
        if len(deviations) < 2:
            errors_list.append("only %d beep(s) near a frame 0 (beeps %d, wraps %d)" % (len(deviations), len(beeps_list), len(zeros)))
        elif max(deviations) - min(deviations) > 40:
            errors_list.append("the audio slides from the video: deviations beep x frame 0 of %s ms" % deviations)
    return errors_list


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--round", dest="round_", choices=("mp4", "hls", "loss"))
    ap.add_argument("--seconds", type=int, default=10)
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
    generate_camera()
    generate_microphone()
    shutil.rmtree(LIBRARY, ignore_errors=True)
    os.makedirs(LIBRARY)
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime85-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    rounds = [("mp4", "chrome", "mp4", 0.0), ("mp4", "server", "mp4", 0.0), ("hls", "chrome", "hls", 0.0), ("loss", "chrome", "mp4", 0.10)]
    if a.round_:
        rounds = [x for x in rounds if x[0] == a.round_]
    failures = []
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer")
            return 1
        # recusas: nome invalido, junto com video=, e o mesmo nome duas vezes
        st1, _ = api("session", "record=../outside")
        st2, _ = api("session", "record=x&video=y")
        print("refusals: invalid name %d, record with video %d" % (st1, st2), flush=True)
        if st1 != 400 or st2 != 400:
            failures.append("refusals: invalid name %d, record with video %d (expected 400)" % (st1, st2))
        for round_, role, fmt_name, loss in rounds:
            name = "grav85-%s-%s" % (round_, role)
            r = run_(nav, role, name, fmt_name, a.seconds, loss)
            with open(os.path.join(RES, "realtime85-%s-%s.json" % (round_, role)), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False, indent=1)
            errors_list, res = check(r, name, fmt_name, loss)
            if round_ == "mp4" and not errors_list:
                # o gravado e um video da biblioteca: abre pela 8.3; e o nome nao grava de novo
                st, j = api("session", "video=" + name)
                if st != 200 or j.get("mode") != "file":
                    errors_list.append("the recording did not open as a library video: %d %s" % (st, j))
                elif j.get("id"):
                    api("close/%d" % j["id"], "")
                st, j = api("session", "record=" + name)
                if st != 409:
                    errors_list.append("recording again under the same name: %d (expected 409)" % st)
            g = res.get("recording") or {}
            print("%-6s %-6s %s  sent %s, recorded %s (%s keys, %s segments), FFmpeg %s, key requests %s, max write %s us, close %s us, missing %s, proxy %s" % (
                round_, role, "OK" if not errors_list else "FAILED", res.get("sentCount"), g.get("recorded"), g.get("keyframes"), g.get("segments"),
                json.dumps(res.get("ffmpeg")), g.get("keyframeRequests"), g.get("writeMaxUs"), g.get("closeUs"), res.get("missing"), r.get("proxy")), flush=True)
            if res.get("segments"):
                print("       segments", json.dumps(res["segments"]), flush=True)
            if res.get("audio"):
                print("       audio", json.dumps(res["audio"], ensure_ascii=False), flush=True)
            failures += ["%s/%s: %s" % (round_, role, e) for e in errors_list]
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
