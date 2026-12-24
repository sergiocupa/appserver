"""Testes praticos da fase 3 (Conectar cliente RTC): coordenacao, nao protocolo.
O cliente nativo (direct_client) conecta SO com o que /api/start/direct mostra."""
import json, os, shlex, subprocess, sys, time, urllib.request, urllib.error

BIN = os.environ.get("PRACTICAL_BIN", ".")   # folder with direct_client(.exe); run.py sets it
BASE = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
T0 = time.time()
results = []

def log(m): print(f"[{time.time()-T0:5.1f}s] {m}", flush=True)
def check(name, cond, info=""):
    results.append(bool(cond)); log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

def http(method, path, body=None, base=BASE):
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(base + path, data=data, method=method, headers={"Content-Type": "application/json"} if data else {})
    try:
        with urllib.request.urlopen(r, timeout=60) as resp: return resp.status, json.loads(resp.read() or b"{}")
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read() or b"{}")
        except Exception: return e.code, {}

def client(cmd, seconds, extra=()):
    """Roda a linha que o servidor mostrou (troca so o nome pelo caminho do exe)."""
    args = shlex.split(cmd)
    args[0] = os.path.join(BIN, "direct_client.exe" if os.name == "nt" else "direct_client")
    args += ["--duration", str(seconds), "--json", "--quiet", *extra]
    p = subprocess.run(args, capture_output=True, text=True, timeout=seconds + 60)
    line = [l for l in p.stdout.splitlines() if l.startswith("RESULT ")]
    return json.loads(line[-1][7:]) if line else {"ok": 0, "reason": (p.stdout + p.stderr)[-300:]}

def direct_sessions(): return http("GET", "/api/direct")[1].get("sessions", [])

if len(sys.argv) > 2 and sys.argv[2] == "off":
    c, r = http("GET", "/api/start/direct")
    check("10 servico desligado: estado inactive e como ligar", c == 503 and r.get("state") == "inactive" and r.get("next") == "enable", r.get("message"))
    sys.exit(0 if all(results) else 1)
if len(sys.argv) > 2 and sys.argv[2] == "empty":
    c, r = http("GET", "/api/start/direct")
    check("11 sem video na biblioteca: no-source, servico de pe", c == 200 and r.get("state") == "no-source" and r.get("port"), f"{r.get('state')} / {r.get('message')}")
    c, r = http("POST", "/api/start/direct", {"source": "file"})
    check("12 pedir arquivo sem video: recusa com o proximo passo", c == 404 and r.get("next") == "select-file", r.get("message"))
    c, r = http("POST", "/api/start/direct", {"source": "camera"})
    o = client(r.get("connect", {}).get("command", "x"), 6) if r.get("state") == "ready" else {}
    check("13 sem video, com camera: conecta e recebe", r.get("state") == "ready" and o.get("video", 0) > 30 and o.get("ok"), f"{o.get('video')} quadros, {o.get('reason')}")
    sys.exit(0 if all(results) else 1)

# --- arquivo
c, r = http("GET", "/api/start/direct")
check("1 estado e como conectar", c == 200 and r.get("state") == "ready" and r.get("connect", {}).get("command"), f"{r.get('connect', {}).get('command')} · {r.get('addresses')}")
cmd = r["connect"]["command"]
video = r.get("video")
o = client(cmd, 6)
check("2 cliente nativo so com os dados mostrados recebe o video do arquivo", o.get("ok") and o.get("video", 0) > 60 and o.get("wrong_object") == 0, f"{o.get('video')} quadros, {o.get('reason')}")

c, r = http("POST", "/api/start/direct", {"source": "file", "video": "nao-existe"})
check("3 video inexistente: recusa antes, fonte nao muda", c == 404 and r.get("state") == "not-found" and r.get("video") == video and r.get("source") == "file", r.get("message"))
c, r = http("POST", "/api/start/direct", {"source": "camera", "device": "nao-existe"})
check("4 camera inexistente: recusa antes, fonte nao muda", c == 404 and r.get("next") == "select-device" and r.get("source") == "file", r.get("message"))

# --- camera
c, r = http("POST", "/api/start/direct", {"source": "camera"})
check("5 escolher a camera do servidor", c == 200 and r.get("source") == "camera" and r.get("state") == "ready", f"{r.get('device', {}).get('name')}")
import threading
mid = {}
def watch():
    time.sleep(5); mid.update(http("GET", "/api/start/direct")[1]); mid["s"] = direct_sessions()
t = threading.Thread(target=watch); t.start()
o = client(cmd, 9)
t.join()
cs = mid.get("s") or [{}]
check("6 cliente recebe a camera (H.264 codificado na hora)", o.get("ok") and o.get("video", 0) > 60, f"{o.get('video')} quadros, {o.get('reason')}, {cs[0].get('width')}x{cs[0].get('height')}@{cs[0].get('fps')}")
check("7 durante: a tela ve o cliente na camera", mid.get("cameraSessions") == 1, f"cameraSessions={mid.get('cameraSessions')}")
time.sleep(2)
c, r = http("GET", "/api/start/direct")
check("8 desconectar libera a camera", r.get("sessions") == 0 and r.get("cameraSessions") == 0, f"sessions={r.get('sessions')}")
o = client(cmd, 6)
check("9 reconectar recebe de novo", o.get("ok") and o.get("video", 0) > 30, f"{o.get('video')} quadros")
# a camera liberada abre por outro caminho (sessao WebRTC do navegador)
c, s = http("POST", "/api/start/camera", {})
c2, ss = (0, {})
if s.get("session"):
    rq = urllib.request.Request(BASE + s["session"]["url"], data=s["session"]["body"].encode(), method="POST", headers={"Content-Type": "text/plain"})
    try:
        with urllib.request.urlopen(rq, timeout=60) as resp: c2, ss = resp.status, json.loads(resp.read())
    except urllib.error.HTTPError as e: c2 = e.code
    if ss.get("id"): http("POST", f"/api/realtime/close/{ss['id']}", {})
check("9b depois do cliente RTC a camera abre de novo (sessao do navegador)", c2 == 200 and ss.get("width", 0) > 0, f"{c2} {ss.get('width')}x{ss.get('height')}")

# troca dentro da sessao: arquivo -> camera e camera -> arquivo
http("POST", "/api/start/direct", {"source": "file", "video": video})
o = client(cmd, 8, ["--send", "open camera"])
check("9c 'open camera' num cliente do arquivo troca para a camera", o.get("ok") and o.get("reply", "").startswith("opened camera"), f"reply='{o.get('reply')}' {o.get('video')} quadros")
http("POST", "/api/start/direct", {"source": "camera"})
o = client(cmd, 8, ["--send", f"open {video}"])
check("9d 'open <id>' num cliente da camera volta ao arquivo", o.get("ok") and o.get("reply") == f"opened {video}", f"reply='{o.get('reply')}' {o.get('video')} quadros")
time.sleep(2)
c, r = http("GET", "/api/start/direct")
check("9e no fim nada fica aberto", r.get("sessions") == 0 and r.get("cameraSessions") == 0)
http("POST", "/api/start/direct", {"source": "file", "video": video})

log(f"RESULTADO: {sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
