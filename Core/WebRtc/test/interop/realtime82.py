#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.2: sinalizacao real no appservertester. Sobe o appservertester (x64/Release), abre o
#  Chrome na pagina dele e, por /api/realtime, negocia uma conexao com o WebRtc proprio nos dois
#  papeis de oferta (o Chrome oferece; o servidor oferece). Confere:
#   - ICE e DTLS conectam (connectionState "connected" no Chrome, "conectada" no servidor);
#   - DataChannel: 20 mensagens de texto e 3 binarias (ate 60 KB) voltam iguais (eco do servidor);
#   - fechar pelo cliente (papel chrome) e pelo servidor (papel server): a sessao sai da tabela
#     do servidor e nenhuma conexao fica viva na biblioteca; no fechamento pelo servidor, o canal
#     fecha no Chrome.
#  uso: python realtime82.py [--role chrome|server] [--browser <exe>]   (sai 77 sem navegador)

import argparse, json, os, socket, subprocess, sys, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
from browser import Browser, find_browser, Failure   # noqa: E402

SERVER = os.path.join(ROOT, "x64", "Release", "appservertester.exe")
PORT = 1234
RES = os.path.join(HERE, "results")

JS = r"""
(async () => {
  const role = %ROLE%;
  const r = {role, stages: []};
  const api = async (route, body, method) => {
    const o = {method: method || (body === undefined ? 'GET' : 'POST')};
    if (body !== undefined) o.body = body;
    const x = await fetch('/api/realtime/' + route, o);
    return {status: x.status, j: await x.json().catch(() => null)};
  };
  const wait = async (f, ms) => { const end = performance.now() + ms; while (performance.now() < end) { if (await f()) return true; await new Promise(z => setTimeout(z, 50)); } return false; };
  const s = await api('session', '');
  if (!s.j || !s.j.ok) return {error: 'session: ' + JSON.stringify(s)};
  const id = r.id = s.j.id;
  const pc = new RTCPeerConnection();
  let dc = null;
  pc.onicecandidate = e => { api('candidate/' + id, e.candidate ? e.candidate.candidate : ''); };
  const t0 = performance.now();
  if (role === 'chrome') {
    dc = pc.createDataChannel('channel82');
    const of = await pc.createOffer();
    await pc.setLocalDescription(of);
    const a = await api('offer/' + id, of.sdp);
    if (!a.j || !a.j.ok) return {error: 'offer refused: ' + JSON.stringify(a.j)};
    await pc.setRemoteDescription({type: 'answer', sdp: a.j.sdp});
  } else {
    const o = await api('server-offer/' + id);
    if (!o.j || !o.j.ok) return {error: 'offer do server: ' + JSON.stringify(o.j)};
    r.serverOfferHasApplication = o.j.sdp.includes('m=application');
    await pc.setRemoteDescription({type: 'offer', sdp: o.j.sdp});
    dc = pc.createDataChannel('channel82');
    const an = await pc.createAnswer();
    await pc.setLocalDescription(an);
    const a = await api('answer/' + id, an.sdp);
    if (!a.j || !a.j.ok) return {error: 'reply refused: ' + JSON.stringify(a.j)};
  }
  const c = await api('candidates/' + id);
  for (const k of (c.j && c.j.candidates) || []) { try { await pc.addIceCandidate({candidate: k, sdpMid: '0'}); } catch (e) {} }
  r.didConnect = await wait(() => pc.connectionState === 'connected', 15000);
  r.msConnect = Math.round(performance.now() - t0);
  r.chromeState = pc.connectionState;
  r.channelOpened = await wait(() => dc.readyState === 'open', 10000);
  if (!r.didConnect || !r.channelOpened) { r.serverState = (await api('state/' + id)).j; return r; }
  const received = [];
  dc.binaryType = 'arraybuffer';
  dc.onmessage = e => received.push(e.data);
  const sent = [];
  for (let i = 0; i < 20; i++) { const t = 'msg-82-' + i + '-' + 'x'.repeat(i * 37); sent.push(t); dc.send(t); }
  for (const tam of [1, 4096, 60000]) { const b = new Uint8Array(tam); for (let i = 0; i < tam; i++) b[i] = (i * 31 + tam) & 255; sent.push(b); dc.send(b); }
  await wait(() => received.length >= sent.length, 10000);
  r.sent = sent.length; r.received = received.length;
  let same = 0;
  for (let i = 0; i < Math.min(sent.length, received.length); i++) {
    const a = sent[i], b = received[i];
    if (typeof a === 'string') { if (a === b) same++; }
    else if (b instanceof ArrayBuffer && b.byteLength === a.length) { const v = new Uint8Array(b); let ok = true; for (let k = 0; k < a.length && ok; k++) ok = v[k] === a[k]; if (ok) same++; }
  }
  r.same = same;
  r.serverState = (await api('state/' + id)).j;
  /* fechamento: no papel chrome fecha o cliente; no papel server, o servidor */
  if (role === 'chrome') {
    pc.close();
    r.sessionLeft = await wait(async () => (await api('state/' + id)).status === 404, 40000);
  } else {
    let channelClosed = false;
    dc.onclose = () => { channelClosed = true; };
    await api('close/' + id, '');
    r.sessionLeft = await wait(async () => (await api('state/' + id)).status === 404, 10000);
    r.channelClosedInChrome = await wait(() => channelClosed, 10000);
    r.chromeStateAfter = pc.connectionState;
    pc.close();
  }
  r.msClose = Math.round(performance.now() - t0);
  await wait(async () => ((await api('state')).j || {}).sessions === 0, 5000);   // the source closes right after the connection
  r.overall = (await api('state')).j;
  return r;
})()
"""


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


def check(r):
    errors_list = []
    if r.get("error"):
        return [r["error"]]
    if not r.get("didConnect"):
        errors_list.append("Chrome did not connect (%s)" % r.get("chromeState"))
    if not r.get("channelOpened"):
        errors_list.append("the DataChannel did not open")
    if r.get("didConnect") and r.get("channelOpened"):
        if r.get("same") != r.get("sent"):
            errors_list.append("echo: %s of %s equal messages (%s received)" % (r.get("same"), r.get("sent"), r.get("received")))
        es = r.get("serverState") or {}
        if not es.get("connected") or es.get("messages", 0) < r.get("sent", 0) or es.get("echoes", 0) < r.get("sent", 0):
            errors_list.append("server state: %s" % json.dumps(es))
        if not r.get("sessionLeft"):
            errors_list.append("after closing, the session remains on the server")
        if r["role"] == "server" and not r.get("channelClosedInChrome"):
            errors_list.append("the server closed and the channel did not close in Chrome")
        g = r.get("overall") or {}
        if g.get("sessions") != 0 or g.get("liveConnections") != 0:
            errors_list.append("after closing: %s sessions and %s connections alive on the server" % (g.get("sessions"), g.get("liveConnections")))
    if r["role"] == "server" and r.get("serverOfferHasApplication") is False:
        errors_list.append("the server offer lacks the m=application")
    return errors_list


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--role", choices=("chrome", "server"))
    ap.add_argument("--browser")
    a = ap.parse_args()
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
    log = open(os.path.join(RES, "realtime82-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT)
    failures = []
    try:
        if not wait_server():
            print("appservertester did not answer on /api/realtime/state")
            return 1
        for role in ([a.role] if a.role else ["chrome", "server"]):
            try:
                with Browser(a.browser, url="http://127.0.0.1:%d/" % PORT) as nav:
                    r = nav.cdp.js(JS.replace("%ROLE%", json.dumps(role)))
                    r = r if isinstance(r, dict) else {"error": "result: %r" % (r,)}
                    r.setdefault("role", role)
                    r["version"] = nav.version()
            except (Failure, OSError) as e:
                r = {"role": role, "error": str(e)}
            with open(os.path.join(RES, "realtime82-%s.json" % role), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False, indent=1)
            errors_list = check(r)
            print("role %-6s %s  connect %s ms, echo %s/%s, close %s ms, server %s" % (
                role, "OK" if not errors_list else "FAILED", r.get("msConnect"), r.get("same"), r.get("sent"), r.get("msClose"),
                json.dumps(r.get("overall"))), flush=True)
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
