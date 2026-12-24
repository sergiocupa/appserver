#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.7: sala com varios navegadores sobre o WebRTC proprio (/api/rooms do appservertester).
#  Dois Chromes, quatro participantes: p1 e p2 num, p3 e p4 no outro. p1, p2 e p3 publicam (um
#  canvas com o numero de cada quadro em 12 bits -- os 4 de cima sao o participante -- e um tom de
#  audio); cada um assina os outros dois; p4 entra sem token, espera, e o servidor o admite: ele so
#  assina os tres. Doze conexoes, uma por publicacao e uma por assinatura. Confere:
#   - sem recodificar: o CRC32c das NALs de video de cada quadro recebido (Encoded Transform no
#     receptor) esta, na mesma ordem, na lista do que o publicador mandou (Encoded Transform no
#     remetente); a primeira e um quadro-chave; quase sem buraco;
#   - cada um ve o publicador certo: o numero de cada quadro decodificado tem o participante do
#     publicador, a ~30 qps; o audio de cada publicador chega a cada assinante;
#   - admissao: sem token espera e nao abre conexao ate ser admitido; recusado continua recusado;
#   - moderacao (achado ADM-05): silenciar o video de p2 para o video dele em todos (o audio
#     continua) e voltar o retoma; expulsar p3 fecha as 6 conexoes que tinham p3, o video dele para
#     de chegar em todos e ele nao entra de novo, nem com o token; p1 sai (4 conexoes) e pode voltar;
#   - no fim, nenhuma conexao no servidor; CPU e memoria do processo medidas sem sala, com a sala
#     cheia e depois (rota /api/health), por conexao.
#  uso: python room87.py [--seconds 8]   (77 sem navegador)

import argparse, json, os, subprocess, sys, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import realtime83                                              # noqa: E402  (porta_livre, espera_servidor)

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
ROOM = "s87"
PUBLISHERS = {"p1": 1, "p2": 2, "p3": 3}
HZ = {"p1": 440, "p2": 660, "p3": 880}

LIB = r"""
(() => {
  if (window.P) return 'ja';
  window.P = {};
  const T = new Uint32Array(256);
  for (let i = 0; i < 256; i++) { let c = i; for (let k = 0; k < 8; k++) c = c & 1 ? (c >>> 1) ^ 0x82F63B78 : c >>> 1; T[i] = c >>> 0; }
  const crc32c = (crc, d, a, b) => { crc = (~crc) >>> 0; for (let i = a; i < b; i++) crc = T[(crc ^ d[i]) & 255] ^ (crc >>> 8); return (~crc) >>> 0; };
  /* CRC32c das NALs de video (1 a 5) de um quadro H.264 Annex-B, e se tem IDR */
  window.vcl = buf => {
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
  };
  const sleep = ms => new Promise(z => setTimeout(z, ms));
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await sleep(50); } return false; };
  window.api = async (route, body) => {
    const o = {method: body === undefined ? 'GET' : 'POST'};
    if (body !== undefined) o.body = body;
    const x = await fetch('/api/rooms/' + route, o);
    return {status: x.status, j: await x.json().catch(() => null)};
  };
  const h264 = () => { const caps = RTCRtpSender.getCapabilities('video').codecs;
    const h = caps.filter(c => c.mimeType === 'video/H264' && /packetization-mode=1/.test(c.sdpFmtpLine || ''));
    return [...h, ...caps.filter(c => c.mimeType !== 'video/H264')]; };
  const signals = async (pc, id) => {
    pc.onicecandidate = e => { api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
    const of = await pc.createOffer(); await pc.setLocalDescription(of);
    const a = await api('offer/' + id, of.sdp);
    if (!a.j || !a.j.ok) throw new Error('offer refused: ' + JSON.stringify(a.j));
    await pc.setRemoteDescription({type: 'answer', sdp: a.j.sdp});
    const seen = new Set();
    const end = performance.now() + 5000;
    while (performance.now() < end) {
      const c = await api('candidates/' + id);
      for (const x of (c.j && c.j.candidates) || []) if (!seen.has(x)) { seen.add(x); await pc.addIceCandidate({candidate: x, sdpMLineIndex: 0}).catch(() => {}); }
      if (c.j && c.j.end) break;
      if (pc.connectionState === 'connected') break;
      await sleep(50);
    }
    return await wait(() => pc.connectionState === 'connected', 15000);
  };
  /* a fonte: canvas 640x360 com o numero (participante nos 4 bits de cima) e um tom */
  window.source = (pid, num, hz) => {
    const screen = document.createElement('canvas'); screen.width = 640; screen.height = 360;
    const ctx = screen.getContext('2d');
    let n = 0;
    const draw = () => {
      const v = (num << 8) | (n & 255);
      ctx.fillStyle = 'rgb(40,40,40)'; ctx.fillRect(0, 0, 640, 360);
      for (let bit = 0; bit < 12; bit++) { ctx.fillStyle = (v >> bit) & 1 ? '#fff' : '#000'; ctx.fillRect(2 * (16 + bit * 24), 70, 36, 220); }
      ctx.fillStyle = 'hsl(' + ((n * 7) % 360) + ',60%,50%)'; ctx.fillRect((n * 9) % 600, 310, 40, 40);   /* algo que anda */
      n++;
    };
    draw();
    const clock = setInterval(draw, 1000 / 30);
    const video = screen.captureStream(30).getVideoTracks()[0];
    const ac = new AudioContext(); const osc = ac.createOscillator(); osc.frequency.value = hz;
    const dst = ac.createMediaStreamDestination(); osc.connect(dst); osc.start(); ac.resume();
    P[pid] = Object.assign(P[pid] || {}, {pid, num, video, audio: dst.stream.getAudioTracks()[0], clock, ac, sentCount: [], rec: {}, pcs: []});
    return true;
  };
  window.publish = async (room, pid) => {
    const p = P[pid];
    const c = await api('connection', 'room=' + room + '&participant=' + pid + '&type=publish');
    if (!c.j || !c.j.ok) return {error: 'connection: ' + JSON.stringify(c)};
    const pc = new RTCPeerConnection({encodedInsertableStreams: true});
    const tv = pc.addTransceiver(p.video, {direction: 'sendonly'});
    if (tv.setCodecPreferences) tv.setCodecPreferences(h264());
    const sv = tv.sender.createEncodedStreams();
    sv.readable.pipeThrough(new TransformStream({transform(f, k) { const [crc, n, key] = vcl(f.data); if (n) p.sentCount.push([crc, key]); k.enqueue(f); }})).pipeTo(sv.writable);
    const ta = pc.addTransceiver(p.audio, {direction: 'sendonly'});
    const sa = ta.sender.createEncodedStreams(); sa.readable.pipeTo(sa.writable);
    p.pub = {pc, id: c.j.id};
    const ok = await signals(pc, c.j.id);
    return {ok, id: c.j.id, state: pc.connectionState};
  };
  window.subscribe = async (room, pid, de) => {
    const p = P[pid] || (P[pid] = {pid, sentCount: [], rec: {}, pcs: []});
    const c = await api('connection', 'room=' + room + '&participant=' + pid + '&type=subscribe&from=' + de);
    if (!c.j || !c.j.ok) return {error: 'connection: ' + JSON.stringify(c), status: c.status};
    const r = p.rec[de] = {crcs: [], keys: 0, seen: 0, last: -1, wrongPid: 0, laps: 0, id: c.j.id};
    const pc = new RTCPeerConnection({encodedInsertableStreams: true});
    r.pc = pc;
    const tv = pc.addTransceiver('video', {direction: 'recvonly'});
    if (tv.setCodecPreferences) tv.setCodecPreferences(RTCRtpReceiver.getCapabilities('video').codecs.filter(c => c.mimeType === 'video/H264').concat(RTCRtpReceiver.getCapabilities('video').codecs.filter(c => c.mimeType !== 'video/H264')));
    pc.addTransceiver('audio', {direction: 'recvonly'});
    pc.ontrack = e => {
      const s = e.receiver.createEncodedStreams();
      if (e.track.kind === 'video') {
        s.readable.pipeThrough(new TransformStream({transform(f, k) { const [crc, n, key] = vcl(f.data); if (n) { r.crcs.push([crc, key]); r.keys += key; } k.enqueue(f); }})).pipeTo(s.writable);
        const v = document.createElement('video'); v.muted = true; v.playsInline = true; v.srcObject = new MediaStream([e.track]);
        document.body.appendChild(v); v.play().catch(() => {});
        const screen = document.createElement('canvas'); screen.width = 320; screen.height = 180;
        const ctx = screen.getContext('2d', {willReadFrequently: true});
        const le = () => {
          if (v.videoWidth) {
            ctx.drawImage(v, 0, 0, 320, 180);
            const b = ctx.getImageData(0, 90, 320, 1).data;
            let num = 0;
            for (let bit = 0; bit < 12; bit++) { const at = (25 + bit * 24) * 4; if ((b[at] + b[at + 1] + b[at + 2]) / 3 > 128) num |= 1 << bit; }
            if (num !== r.last) {
              r.seen++;
              if ((num >> 8) !== r.expected) r.wrongPid++;
              if (r.last >= 0 && (num & 255) < (r.last & 255)) r.laps++;
              r.last = num;
            }
          }
          v.requestVideoFrameCallback(le);
        };
        v.requestVideoFrameCallback(le);
      } else {
        s.readable.pipeTo(s.writable);
        const a = document.createElement('audio'); a.srcObject = new MediaStream([e.track]); a.play().catch(() => {});
      }
    };
    r.expected = %NUMBERS%[de];
    const ok = await signals(pc, c.j.id);
    return {ok, id: c.j.id, state: pc.connectionState};
  };
  /* resumo (sem as listas): o que cada um recebeu de cada publicador */
  window.summary = async () => {
    const o = {};
    for (const pid in P) {
      const p = P[pid]; const x = o[pid] = {sentCount: p.sentCount.length, pub: p.pub ? p.pub.pc.connectionState : null, rec: {}};
      for (const de in p.rec) {
        const r = p.rec[de]; let audio = 0, video = 0;
        try { const st = await r.pc.getStats(); for (const v of st.values()) if (v.type === 'inbound-rtp') { if (v.kind === 'audio') audio = v.packetsReceived; else video = v.framesDecoded; } } catch (e) {}
        x.rec[de] = {crcs: r.crcs.length, keys: r.keys, seen: r.seen, wrongPid: r.wrongPid, laps: r.laps, audio, decoded: video, state: r.pc.connectionState};
      }
    }
    return o;
  };
  window.lists = () => { const o = {}; for (const pid in P) { o[pid] = {sentCount: P[pid].sentCount, rec: {}}; for (const de in P[pid].rec) o[pid].rec[de] = P[pid].rec[de].crcs; } return o; };
  window.closeAll = () => { for (const pid in P) { const p = P[pid]; if (p.pub) p.pub.pc.close(); for (const de in p.rec) p.rec[de].pc.close(); if (p.clock) clearInterval(p.clock); if (p.video) p.video.stop(); } return true; };
  return 'ok';
})()
""".replace("%NUMBERS%", json.dumps(PUBLISHERS))


def log(m):
    print("[%s] %s" % (time.strftime("%H:%M:%S"), m), flush=True)


def http(route, body=None):
    url = "http://127.0.0.1:%d/api/%s" % (PORT, route)
    req = urllib.request.Request(url, data=body.encode() if body is not None else None, method="POST" if body is not None else "GET")
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read().decode("utf-8"))
        except ValueError:
            return e.code, None


def health():
    st, j = http("health")
    if st != 200 or not j:
        return None
    return {"cpu": j["cpu"]["percent"], "rssMb": round(j["memory"]["rssBytes"] / 1048576, 1), "blocks": j["memory"]["poolLiveBlocks"]}


def cpu_average(seconds):
    v = []
    for _ in range(seconds * 2):
        s = health()
        if s:
            v.append(s["cpu"])
        time.sleep(0.5)
    return round(sum(v) / len(v), 1) if v else None


def subsequencia(env, rec):
    """rec (lista de [crc, chave]) na mesma ordem dentro de env: (fora, buracos, primeira_chave)."""
    pos = {}
    for i, (c, _) in enumerate(env):
        pos.setdefault(c, []).append(i)
    outside = gaps = 0
    ult = -1
    for c, _ in rec:
        cand = [i for i in pos.get(c, []) if i > ult]
        if not cand:
            outside += 1
            continue
        i = cand[0]
        if ult >= 0 and i != ult + 1:
            gaps += 1
        ult = i
    return outside, gaps, bool(rec) and rec[0][1] == 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--seconds", type=int, default=8)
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
    slog = open(os.path.join(RES, "room87-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=slog, stderr=subprocess.STDOUT)
    errors_list, res = [], {}
    browsers = []
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer")
            return 1
        time.sleep(2)
        res["healthNoRoom"] = dict(health() or {}, cpuMedia=cpu_average(3))
        log("without room: %s" % res["healthNoRoom"])
        # sala com sala de espera; tokens dos publicadores
        for pid in PUBLISHERS:
            st, j = http("rooms/create", "room=%s&lobby=1&token=tok-%s&client=%s&role=publisher" % (ROOM, pid, pid))
            if st != 200: errors_list.append("cria %s: %s %s" % (pid, st, j))
        for pid in PUBLISHERS:
            st, j = http("rooms/join", "room=%s&participant=%s&token=tok-%s" % (ROOM, pid, pid))
            if st != 200 or j.get("admission") != "auto" or j.get("role") != "publisher": errors_list.append("entra %s: %s %s" % (pid, st, j))
        # p4 sem token espera; antes de admitido nao abre conexao; p5 e recusado e continua
        st, j = http("rooms/join", "room=%s&participant=p4" % ROOM)
        if j.get("admission") != "lobby": errors_list.append("p4 without token should wait: %s %s" % (st, j))
        st, j = http("rooms/connection", "room=%s&participant=p4&type=subscribe&from=p1" % ROOM)
        if st == 200: errors_list.append("p4 opened a connection before being admitted")
        http("rooms/join", "room=%s&participant=p5" % ROOM)
        http("rooms/moderate", "room=%s&participant=p5&action=reject" % ROOM)
        st, j = http("rooms/join", "room=%s&participant=p5" % ROOM)
        if st != 403 or j.get("admission") != "rejected": errors_list.append("refused p5 got in again: %s %s" % (st, j))
        st, j = http("rooms/moderate", "room=%s&participant=p4&action=admit" % ROOM)
        if st != 200: errors_list.append("admite p4: %s %s" % (st, j))
        st, j = http("rooms/connection", "room=%s&participant=p4&type=publish" % ROOM)
        if st == 200: errors_list.append("p4 (subscriber) opened a publish connection")

        extras = ["--allow-loopback-in-peer-connection", "--autoplay-policy=no-user-gesture-required"]
        url = "http://127.0.0.1:%d/" % PORT
        for _ in range(2):
            browsers.append(Browser(nav, extras=extras, url=url).__enter__())
        where = {"p1": browsers[0], "p2": browsers[0], "p3": browsers[1], "p4": browsers[1]}
        for n in browsers:
            n.cdp.js(LIB)
        for pid, num in PUBLISHERS.items():
            where[pid].cdp.js("source(%s, %d, %d)" % (json.dumps(pid), num, HZ[pid]))
            r = where[pid].cdp.js("publish(%s, %s)" % (json.dumps(ROOM), json.dumps(pid)))
            log("publish %s: %s" % (pid, r))
            if not (r or {}).get("ok"): errors_list.append("publish %s: %s" % (pid, r))
        pairs = [(s, p) for s in ("p1", "p2", "p3", "p4") for p in PUBLISHERS if s != p]
        for s, p in pairs:
            r = where[s].cdp.js("subscribe(%s, %s, %s)" % (json.dumps(ROOM), json.dumps(s), json.dumps(p)))
            if not (r or {}).get("ok"): errors_list.append("subscribe %s<-%s: %s" % (s, p, r))
        log("%d subscriptions connected; %d s of full room" % (len(pairs), a.seconds))
        full_cpu = cpu_average(a.seconds)
        res["healthFullRoom"] = dict(health() or {}, cpuMedia=full_cpu)
        _, est = http("rooms/state")
        res["connectionsInFullRoom"] = est.get("connections")
        summary1 = {}
        for n in browsers:
            summary1.update(n.cdp.js("summary()"))
        res["summary1"] = summary1
        for s, p in pairs:
            r = summary1.get(s, {}).get("rec", {}).get(p, {})
            fps = r.get("seen", 0) / float(a.seconds)
            if r.get("wrongPid"): errors_list.append("%s<-%s: %d frames with the wrong participant" % (s, p, r["wrongPid"]))
            if fps < 15: errors_list.append("%s<-%s: %.1f frames/s shown (%s)" % (s, p, fps, r))
            if r.get("audio", 0) < 40 * (a.seconds - 1): errors_list.append("%s<-%s: %s audio packets" % (s, p, r.get("audio")))
        log("full room: %s" % json.dumps({"%s<-%s" % (s, p): summary1.get(s, {}).get("rec", {}).get(p, {}).get("seen") for s, p in pairs}))

        # silenciar o video de p2: para em todos; o audio continua; voltar retoma
        def conta(de_, field):
            o = {}
            for n in browsers:
                for s, x in n.cdp.js("summary()").items():
                    if de_ in x["rec"]:
                        o[s] = x["rec"][de_][field]
            return o
        http("rooms/moderate", "room=%s&participant=p2&action=mute-video" % ROOM)
        time.sleep(0.7)
        v0, a0 = conta("p2", "seen"), conta("p2", "audio")
        time.sleep(3)
        v1, a1 = conta("p2", "seen"), conta("p2", "audio")
        http("rooms/moderate", "room=%s&participant=p2&action=unmute-video" % ROOM)
        time.sleep(3)
        v2 = conta("p2", "seen")
        res["silenceP2"] = {"seen": [v0, v1, v2], "audio": [a0, a1]}
        for s in v0:
            if v1[s] - v0[s] > 2: errors_list.append("muted p2 video kept arriving at %s (%d frames in 3 s)" % (s, v1[s] - v0[s]))
            if a1[s] - a0[s] < 100: errors_list.append("p2 audio stopped at %s with the video muted (%d packets in 3 s)" % (s, a1[s] - a0[s]))
            if v2[s] - v1[s] < 30: errors_list.append("p2 video did not return at %s (%d frames in 3 s)" % (s, v2[s] - v1[s]))
        log("p2 silence: %s" % res["silenceP2"])

        # expulsar p3: 6 conexoes fecham, o video dele para em todos, ele nao volta
        st, j = http("rooms/moderate", "room=%s&participant=p3&action=kick&reason=teste" % ROOM)
        res["kickP3"] = j
        if st != 200 or j.get("connectionsClosed") != 6: errors_list.append("kick p3: %s %s (expected 6 connections)" % (st, j))
        time.sleep(0.7)
        e0 = conta("p3", "seen")
        time.sleep(2.5)
        e1 = conta("p3", "seen")
        for s in e0:
            if e1[s] - e0[s] > 2: errors_list.append("expelled p3 video kept arriving at %s (%d frames)" % (s, e1[s] - e0[s]))
        _, est = http("rooms/state")
        room = (est.get("rooms") or [{}])[0]
        if any(x["participant"] == "p3" for x in room.get("publications", [])) or any("p3" in (x["subscriber"], x["publisher"]) for x in room.get("subscriptions", [])):
            errors_list.append("expelled p3 is still in the router: %s" % room)
        st, j = http("rooms/join", "room=%s&participant=p3&token=tok-p3" % ROOM)
        if st != 403: errors_list.append("expelled p3 got in again with the token: %s %s" % (st, j))
        res["connectionsAfterKick"] = est.get("connections")
        log("expel p3: %s; p3 frames afterwards: %s -> %s" % (res["kickP3"], e0, e1))

        # p1 sai: 4 conexoes; volta
        st, j = http("rooms/leave", "room=%s&participant=p1" % ROOM)
        if st != 200 or j.get("connectionsClosed") != 4: errors_list.append("p1 leaves: %s %s (expected 4 connections)" % (st, j))
        st, j = http("rooms/join", "room=%s&participant=p1&token=tok-p1" % ROOM)
        if st != 200 or j.get("admission") != "auto": errors_list.append("p1 did not return: %s %s" % (st, j))

        # sem recodificar: o que cada um recebeu esta na lista do que o publicador mandou
        lists = {}
        for n in browsers:
            lists.update(n.cdp.js("lists()"))
        res["crc"] = {}
        for s, p in pairs:
            env = lists.get(p, {}).get("sentCount", [])
            rec = lists.get(s, {}).get("rec", {}).get(p, [])
            outside, gaps, key = subsequencia(env, rec)
            res["crc"]["%s<-%s" % (s, p)] = {"sentCount": len(env), "receivedCount": len(rec), "outside": outside, "holes": gaps, "startsOnKey": key}
            limit = 2 if p == "p2" else 1     # p2: a volta do silencio e um buraco
            if not rec or outside or not key or gaps > limit or len(rec) < 15 * a.seconds:
                errors_list.append("%s<-%s: %d received, %d outside the publisher's list, %d gaps, starts on key %s" % (s, p, len(rec), outside, gaps, key))
        log("crc: %s" % json.dumps(res["crc"]))
        for n in browsers:
            n.cdp.js("closeAll()")
        end = time.time() + 20
        while time.time() < end:
            _, est = http("rooms/state")
            if est.get("connections") == 0 and est.get("liveConnections") == 0:
                break
            time.sleep(0.5)
        res["connectionsAtEnd"] = (est.get("connections"), est.get("liveConnections"))
        if est.get("connections") or est.get("liveConnections"): errors_list.append("connections open at the end: %s" % (res["connectionsAtEnd"],))
        # a conexao fechada pelo navegador sai do roteador (nada aponta para a vaga liberada)
        rest = [(x.get("publications"), x.get("subscriptions")) for x in est.get("rooms") or [] if x.get("publications") or x.get("subscriptions")]
        if rest: errors_list.append("the router still has publications or subscriptions after everything closed: %s" % rest)
        time.sleep(2)
        res["healthAfter"] = health()
        sc, cc = res["healthNoRoom"], res["healthFullRoom"]
        n = res["connectionsInFullRoom"] or 12
        if sc.get("cpuMedia") is not None and cc.get("cpuMedia") is not None:
            res["perConnection"] = {"cpuPercent": round((cc["cpuMedia"] - sc["cpuMedia"]) / n, 2), "rssMb": round((cc["rssMb"] - sc["rssMb"]) / n, 2),
                                 "blocks": int((cc["blocks"] - sc["blocks"]) / n), "conns": n}
        log("health: without room %s, full %s, afterwards %s; per connection %s" % (sc, cc, res["healthAfter"], res.get("perConnection")))
    except (Failure, OSError) as e:
        errors_list.append("excecao: %s" % e)
    finally:
        for n in browsers:
            try:
                errors_list += ["console: %s" % c for c in n.cdp.errors_list()[:3]]
            except Exception:
                pass
            n.__exit__(None, None, None)
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
        slog.close()
    with open(os.path.join(RES, "room87.json"), "w", encoding="utf-8") as f:
        json.dump({"result": res, "errors": errors_list}, f, ensure_ascii=False, indent=1)
    for e in errors_list:
        print("FAIL", e)
    print("OK" if not errors_list else "FAILED")
    return 1 if errors_list else 0


if __name__ == "__main__":
    sys.exit(main())
