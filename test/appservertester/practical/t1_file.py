"""Testes praticos da fase 1 (Abrir arquivo): coordenacao, nao protocolo."""
import os, json, re, sys, time, threading, urllib.request, urllib.error

BASE = os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
MEDIA = sys.argv[1]
T0 = time.time()
results = []

def log(msg):
    print(f"[{time.time()-T0:6.1f}s] {msg}", flush=True)

def req(method, path, body=None, headers=None, timeout=60):
    r = urllib.request.Request(BASE + path, data=body, method=method, headers=headers or {})
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()

def jreq(method, path, body=None, headers=None):
    code, data = req(method, path, body, headers)
    try:
        return code, json.loads(data)
    except Exception:
        return code, {"raw": data[:200].decode("latin1")}

def upload(name):
    with open(f"{MEDIA}/{name}", "rb") as f:
        data = f.read()
    return jreq("POST", "/api/start/file", data, {"Content-Type": "application/octet-stream", "X-File-Name": name})

def state(i):
    return jreq("GET", f"/api/start/state/{i}")

def wait_state(i, wanted, limit=240):
    end = time.time() + limit
    last = None
    while time.time() < end:
        _, st = state(i)
        if st.get("state") != last:
            last = st.get("state"); log(f"   {i}: {last}")
        if last in wanted:
            return st
        time.sleep(0.5)
    return st

def check(name, cond, info=""):
    results.append((name, bool(cond)))
    log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

# 1. primeiro uso
log("1. abrir a.mp4")
code, st = upload("a.mp4")
a = st.get("id")
check("1a upload inicia o preparo", st.get("state") == "preparing" and st.get("progress"), f"{code} {st.get('state')} next={st.get('next')}")
eff = st.get("effective", {})
check("1b configuracao efetiva", eff.get("protocol") == "dash" and eff.get("codec") == "h264" and eff.get("width") == 640 and eff.get("height") == 360 and eff.get("fps", 0) > 24, json.dumps(eff))
st = wait_state(a, {"ready", "failed"})
check("1c fica pronta com play", st.get("state") == "ready" and st.get("next") == "play" and st.get("play"), st.get("play", ""))
c, _ = req("GET", st.get("play", "/x"))
check("1d manifesto publicado responde", c == 200, str(c))

# 2. reabrir
log("2. abrir a.mp4 de novo")
t = time.time(); code, st = upload("a.mp4")
check("2 reabrir reaproveita sem trabalho", st.get("id") == a and st.get("state") == "ready" and st.get("reused") is True, f"{st.get('state')} reused={st.get('reused')} {time.time()-t:.2f}s")

# 3. duas abas
log("3. b.mp4 em duas requisicoes ao mesmo tempo")
outs = []
th = [threading.Thread(target=lambda: outs.append(upload("b.mp4"))) for _ in range(2)]
[x.start() for x in th]; [x.join() for x in th]
ids = {o[1].get("id") for o in outs}
check("3a mesma sessao nas duas", len(ids) == 1, str([(o[1].get('id'), o[1].get('state'), o[1].get('reused')) for o in outs]))
b = ids.pop()
check("3b as duas acompanham o mesmo preparo", all(o[1].get("progress") and o[1].get("state") == "preparing" for o in outs))
st = wait_state(b, {"ready", "failed"})
check("3c pronta", st.get("state") == "ready")
started = len(re.findall(r"\[start\] #\d+ " + re.escape(b) + r": preparation started", open(sys.argv[2], encoding="utf-8", errors="replace").read()))
check("3d um unico preparo no servidor", started == 1, f"{started} 'preparation started' no log")

# 4. links: sem fonte e sem segmentos; ler nao inicia trabalho
log("4. links")
_, st = state("naoexiste123")
check("4a sessao inexistente", st.get("state") == "not-found" and st.get("next") == "select-file")
_, s = jreq("POST", "/api/session/create", json.dumps({"name": "vazia"}).encode(), {"Content-Type": "application/json"})
empty = s.get("id")
_, st = state(empty)
check("4b sessao sem fonte", st.get("state") == "no-source" and st.get("next") == "select-file", st.get("message"))
_, s = jreq("POST", "/api/session/create", json.dumps({"name": "sem-segmentos"}).encode(), {"Content-Type": "application/json"})
with open(f"{MEDIA}/c.mp4", "rb") as f:
    _, plan = jreq("POST", "/api/video/prepare", f.read(), {"Content-Type": "application/octet-stream", "X-Hls-Folder": s["id"], "X-File-Name": "c.mp4"})
cid = plan.get("folder")
_, st1 = state(cid); time.sleep(2); _, st2 = state(cid)
check("4c fonte sem segmentos e ler nao inicia", st1.get("state") == "not-prepared" and st2.get("state") == "not-prepared" and st1.get("next") == "prepare", f"{st1.get('state')} -> {st2.get('state')}")

# 6. cancelar no meio e preparar de novo
log("6. preparar c, cancelar no meio, preparar de novo")
_, st = jreq("POST", f"/api/start/prepare/{cid}")
check("6a preparar explicito inicia", st.get("state") == "preparing", st.get("state"))
time.sleep(0.3)    # a short preparation (Linux is fast) must still be running when cancelled
req("GET", f"/api/session/cancel/{cid}")
st = wait_state(cid, {"cancelled", "ready", "failed"}, 60)
check("6b cancelada oferece tentar de novo", st.get("state") == "cancelled" and st.get("next") == "retry", f"{st.get('state')} '{st.get('message')}'")
_, st = jreq("POST", f"/api/start/prepare/{cid}")
st = wait_state(cid, {"ready", "failed"})
check("6c retomada fica pronta", st.get("state") == "ready")

# 5. arquivo invalido
log("5. arquivo invalido")
_, before = jreq("GET", "/api/session/list")
code, st = upload("bad.mp4")
_, after = jreq("GET", "/api/session/list")
nb, na = len(before.get("sessions", [])), len(after.get("sessions", []))
check("5 invalido: motivo simples e nenhuma sessao sobra", st.get("state") == "invalid" and st.get("next") == "select-file" and nb == na, f"{code} '{st.get('message')}' sessoes {nb}->{na}")

# 7. rotas antigas
log("7. rotas antigas")
c1, _ = req("GET", "/api/session/list")
c2, s2 = jreq("GET", f"/api/session/get/{a}")
check("7 rotas antigas respondem", c1 == 200 and c2 == 200 and s2.get("formats", {}).get("dash"), f"{c1} {c2}")

ok = sum(1 for _, r in results if r)
log(f"RESULTADO: {ok}/{len(results)}")
sys.exit(0 if ok == len(results) else 1)
