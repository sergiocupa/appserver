#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  DataChannel com o Chrome real (etapa 2.12): a outra ponta e o data_channel.exe (ICE, DTLS e o
#  nosso SCTP + DCEP). Tudo em loopback (--allow-loopback-in-peer-connection).
#
#  O Chrome oferece so dados e cria os canais: confiavel ('eco'), nao ordenado ('solto'), sem
#  retransmissao ('rexmit0'), com tempo de vida ('vida', protocolo 'p-vida') e negociado (id 40).
#  A nossa ponta devolve tudo o que chega. O JavaScript confere:
#    - os ecos de texto e binario de 0 B a 256 KB, byte a byte;
#    - lotes de 100 mensagens nos canais nao ordenado, sem retransmissao, com tempo de vida e negociado;
#    - um canal criado depois da conexao;
#    - o canal que a nossa ponta abre ('do-servidor', protocolo 'wrtc') e as 5 mensagens dela
#      (texto, binario de 1000 e de 200000 bytes, texto vazio, binario vazio);
#    - o fechamento pelos dois lados (o Chrome fecha 'eco'; a nossa ponta fecha 'do-servidor');
#    - a paridade dos ids pelo papel DTLS (cliente pares, servidor impares).
#  Roda com a nossa ponta como cliente DTLS e depois como servidor.
#
#  uso: python data_channel.py [--browser <exe>] [--role cliente|servidor|ambos]

import argparse, json, os, re, subprocess, sys, tempfile, time, shutil
from browser import Browser, Failure, ROOT

EXE = os.path.join(ROOT, "x64", "Release", "tools", "data_channel.exe")

JS_OFFER = r"""
(async () => {
  const pc = new RTCPeerConnection(); window.pc = pc;
  const r = window.res = { server: null }; window.from_server = null;
  window.check = (u, without) => { for (let i = 0; i < u.length; i++) if (u[i] !== ((without * 131 + i * 7 + 3) & 255)) return false; return true; };
  const C = window.channels = {
    echo: pc.createDataChannel('echo'),
    loose: pc.createDataChannel('loose', { ordered: false }),
    rexmit0: pc.createDataChannel('rexmit0', { ordered: false, maxRetransmits: 0 }),
    life: pc.createDataChannel('life', { maxPacketLifeTime: 3000, protocol: 'p-life' }),
    neg: pc.createDataChannel('wasNegotiated', { negotiated: true, id: 40 }),
  };
  for (const c of Object.values(C)) c.binaryType = 'arraybuffer';
  pc.ondatachannel = e => {
    const c = e.channel; c.binaryType = 'arraybuffer'; window.from_server = c;
    const s = r.server = { label: c.label, protocol: c.protocol, id: c.id, ordered: c.ordered, maxRetransmits: c.maxRetransmits,
                             maxPacketLifeTime: c.maxPacketLifeTime, negotiated: c.negotiated, msgs: [], closed: false };
    c.onmessage = m => s.msgs.push(typeof m.data === 'string' ? { t: 's', n: m.data.length, v: m.data.slice(0, 40) }
                                    : { t: 'b', n: m.data.byteLength, ok: check(new Uint8Array(m.data), m.data.byteLength === 1000 ? 1 : 2) });
    c.onclose = () => { s.closed = true; };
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

JS_TEST = r"""
(async () => {
  const r = window.res, C = window.channels;
  const wait = (p, ms, o) => Promise.race([p, new Promise(ok => setTimeout(() => ok(o), ms))]);
  const opens = c => c.readyState === 'open' ? Promise.resolve(true) : new Promise(ok => c.addEventListener('open', () => ok(true), { once: true }));
  const closed = c => c.readyState === 'closed' ? Promise.resolve(true) : new Promise(ok => c.addEventListener('close', () => ok(true), { once: true }));
  const t0 = performance.now();
  r.opened = await wait(Promise.all(Object.values(C).map(opens)).then(() => true), 15000, false);
  r.ms_open = Math.round(performance.now() - t0);
  r.ids = {}; for (const [k, c] of Object.entries(C)) r.ids[k] = c.id;
  if (!r.opened) { r.states = Object.fromEntries(Object.entries(C).map(([k, c]) => [k, c.readyState])); return JSON.stringify(r); }
  const queue = new Map();
  const listen = c => { queue.set(c, []); c.onmessage = m => queue.get(c).push(m.data); };
  Object.values(C).forEach(listen);
  const receive = async (c, n, ms) => {
    const f = queue.get(c), end = performance.now() + ms;
    while (f.length < n && performance.now() < end) await new Promise(ok => setTimeout(ok, 5));
    return f.splice(0, Math.min(n, f.length));
  };
  const text = (n, s) => { const a = new Array(n); for (let i = 0; i < n; i++) a[i] = String.fromCharCode(97 + ((s + i * 7) % 26)); return a.join(''); };
  const bin = (n, s) => { const u = new Uint8Array(n); for (let i = 0; i < n; i++) u[i] = (s * 131 + i * 7 + 3) & 255; return u; };
  const equal = (a, u) => { if (!(a instanceof ArrayBuffer) || a.byteLength !== u.length) return false; const x = new Uint8Array(a); for (let i = 0; i < x.length; i++) if (x[i] !== u[i]) return false; return true; };
  /* 1) eco */
  const T = [0, 1, 100, 1172, 1173, 16384, 65535, 65536, 262144];
  r.echo = { correct: 0, total: 0, failures: [] };
  for (const n of T) for (const b of [false, true]) {
    const m = b ? bin(n, n + 1) : text(n, n);
    C.echo.send(m); r.echo.total++;
    const [v] = await receive(C.echo, 1, 5000);
    const ok = v !== undefined && (b ? equal(v, m) : v === m);
    if (ok) r.echo.correct++;
    else r.echo.failures.push({ n, binary: b, type: typeof v, tam: v === undefined ? -1 : (v.byteLength !== undefined ? v.byteLength : v.length) });
  }
  /* 2) lotes: 100 de 1000 bytes; o 1o byte diz qual e (131 e impar: (i*131+3) mod 256 nao repete) */
  r.batch = {};
  for (const k of ['loose', 'rexmit0', 'life', 'neg']) {
    const c = C[k], which = new Map();
    for (let i = 0; i < 100; i++) { which.set((i * 131 + 3) & 255, i); c.send(bin(1000, i)); }
    const v = await receive(c, 100, 5000);
    let correct = 0, outside = 0, last = -1; const seen = new Set();
    for (const x of v) {
      const i = which.get(new Uint8Array(x)[0]);
      if (i === undefined || seen.has(i) || !equal(x, bin(1000, i))) continue;
      seen.add(i); correct++; if (i < last) outside++; last = i;
    }
    r.batch[k] = { returned: v.length, correct, out_of_order: outside };
  }
  /* 3) canal criado com a conexao ja aberta */
  const late = pc.createDataChannel('late', { protocol: 'p-late' }); late.binaryType = 'arraybuffer'; listen(late);
  r.late = { opened: await wait(opens(late), 5000, false), id: late.id };
  if (r.late.opened) { late.send('after'); const [v] = await receive(late, 1, 3000); r.late.echo = v === 'after'; }
  /* 4) as 5 mensagens do canal da nossa ponta */
  const endS = performance.now() + 5000;
  while ((!r.server || r.server.msgs.length < 5) && performance.now() < endS) await new Promise(ok => setTimeout(ok, 10));
  /* 5) fechamento pelos dois lados */
  C.echo.close();
  r.echo_closed = await wait(closed(C.echo), 5000, false);
  if (window.from_server) { window.from_server.send('close'); r.server_closed = await wait(closed(window.from_server), 5000, false); }
  r.loose_open = C.loose.readyState;
  /* 6) estatisticas */
  r.stats = [];
  (await pc.getStats()).forEach(s => {
    if (s.type === 'data-channel') r.stats.push({ label: s.label, id: s.dataChannelIdentifier, state: s.state, env: s.messagesSent, rec: s.messagesReceived });
    if (s.type === 'transport') r.transport = { dtls: s.dtlsState, role: s.dtlsRole, tls: s.tlsVersion, cipher: s.dtlsCipher };
  });
  return JSON.stringify(r);
})()
"""


def check(r, output, role):
    """Lista de problemas (vazia = tudo certo)."""
    p = []
    if not r.get("opened"):
        return ["the channels did not open: %s" % r.get("states")]
    chrome_pair = 1 if role == "client" else 0              # o Chrome tem o outro papel DTLS
    for k, i in r["ids"].items():
        if k == "neg":
            if i != 40: p.append("negotiated with id %s" % i)
        elif i % 2 != chrome_pair:
            p.append("Chrome channel %s with id %d (wrong parity for Chrome %s DTLS)" % (k, i, "server" if role == "client" else "client"))
    e = r["echo"]
    if e["correct"] != e["total"]: p.append("echo: %d of %d right; failures %s" % (e["correct"], e["total"], e["failures"]))
    for k, v in r["batch"].items():
        if v["correct"] != 100: p.append("lote %s: %s" % (k, v))
    t = r.get("late", {})
    if not t.get("opened") or not t.get("echo") or t.get("id", 0) % 2 != chrome_pair: p.append("channel created later: %s" % t)
    s = r.get("server")
    if not s:
        p.append("Chrome did not see the channel from our side")
    else:
        if s["label"] != "do-server" or s["protocol"] != "wrtc" or not s["ordered"] or s["negotiated"] or s["id"] % 2 == chrome_pair:
            p.append("channel from our side seen by Chrome: %s" % {k: s[k] for k in s if k != "msgs"})
        m = s["msgs"]
        expected_value = [("s", 21), ("b", 1000), ("s", 0), ("b", 0), ("b", 200000)]
        if [(x["t"], x["n"]) for x in m] != expected_value or m[0].get("v") != "hello from the server" or not m[1].get("ok") or not m[4].get("ok"):
            p.append("messages of the channel from our side: %s" % m)
    if not r.get("echo_closed"): p.append("the 'echo' closed by Chrome did not close")
    if not r.get("server_closed"): p.append("the channel closed by our side did not close in Chrome")
    if r.get("loose_open") != "open": p.append("the closing took the 'unreliable' channel along (%s)" % r.get("loose_open"))
    if "checksum errors 0," not in output: p.append("our side refused packets because of the checksum (CRC32c)")
    if not re.search(r"closed: id %d\b" % r["ids"]["echo"], output): p.append("our side did not see the 'echo' close")
    return p


def run_(nav, role):
    tmp = tempfile.mkdtemp(prefix="webrtc-dc-")
    offer, response_ = os.path.join(tmp, "offer.sdp"), os.path.join(tmp, "reply.sdp")
    sdp = nav.cdp.js(JS_OFFER)
    with open(offer, "w", newline="") as f:
        f.write(sdp)
    lines = [l for l in sdp.splitlines() if l.startswith(("m=", "a=sctp-port", "a=max-message-size"))]
    print("== our side as DTLS %s; Chrome offer: %s" % (role, lines))
    proc = subprocess.Popen([EXE, offer, response_, role, "60"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    end = time.time() + 10
    while time.time() < end and not os.path.exists(response_) and proc.poll() is None:
        time.sleep(0.05)
    if not os.path.exists(response_):
        proc.kill(); print(proc.stdout.read()); return ["the tool did not write the answer"]
    time.sleep(0.1)
    with open(response_, newline="") as f:
        text_ = f.read()
    rr = nav.cdp.js("pc.setRemoteDescription({type: 'answer', sdp: %s}).then(() => 'ok', e => 'error: ' + e)" % json.dumps(text_))
    if rr != "ok":
        proc.kill(); print(proc.stdout.read()); return ["setRemoteDescription: %s" % rr]
    t0 = time.time()
    r = json.loads(nav.cdp.js(JS_TEST))
    spent = time.time() - t0
    nav.cdp.js("pc.close(), 'closed'")
    try:
        output, _ = proc.communicate(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill(); output, _ = proc.communicate()
    print(output.rstrip())
    print("Chrome (%.1f s): open %s ms; ids %s; echo %d/%d; batches %s; late %s" % (spent, r.get("ms_open"), r.get("ids"), r["echo"]["correct"] if "echo" in r else 0,
          r["echo"]["total"] if "echo" in r else 0, r.get("batch"), r.get("late")))
    if r.get("server"):
        s = r["server"]
        print("Chrome saw the channel from our side: id %s, '%s', protocol '%s', ordered %s; messages %s; closed %s" % (
            s["id"], s["label"], s["protocol"], s["ordered"], [(x["t"], x["n"], x.get("v", x.get("ok"))) for x in s["msgs"]], r.get("server_closed")))
    print("Chrome: transport %s; channel statistics %s" % (r.get("transport"), r.get("stats")))
    shutil.rmtree(tmp, ignore_errors=True)
    return check(r, output, role)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser", default=None)
    ap.add_argument("--role", default="both", choices=["client", "server", "both"])
    a = ap.parse_args()
    if not os.path.exists(EXE):
        print("data_channel: build first (test/tools/build_tools.bat)"); return 1
    roles = ["client", "server"] if a.role == "both" else [a.role]
    failures = 0
    with Browser(a.browser, extras=["--allow-loopback-in-peer-connection"]) as nav:
        if not nav.cdp:
            print("data_channel: no browser found"); return 77
        print("browser:", nav.version())
        for role in roles:
            problems = run_(nav, role)
            print("RESULT (%s): %s" % (role, "ok" if not problems else "FAILED"))
            for x in problems:
                print("  -", x)
            failures += bool(problems)
    return 1 if failures else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Failure as e:
        print("data_channel: failure:", e); sys.exit(1)
