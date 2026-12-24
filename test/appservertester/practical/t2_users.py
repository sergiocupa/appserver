"""Testes praticos do controle de usuarios: o que cada um consegue fazer, local e pela rede."""
import json, os, sys, time, urllib.request, urllib.error

LOCAL = "http://127.0.0.1:1234"
REMOTE = f"http://{sys.argv[2]}:1234"      # IP da rede da propria maquina: chega como acesso remoto
PHASE = sys.argv[1]                          # closed | reopen | public
T0 = time.time()
results = []

def log(m): print(f"[{time.time()-T0:5.1f}s] {m}", flush=True)

def req(base, method, path, body=None, cookie=None):
    h = {}
    data = None
    if body is not None:
        data = json.dumps(body).encode(); h["Content-Type"] = "application/json"
    if cookie: h["Cookie"] = cookie
    r = urllib.request.Request(base + path, data=data, method=method, headers=h)
    try:
        with urllib.request.urlopen(r, timeout=30) as resp:
            code, raw, hdr = resp.status, resp.read(), resp.headers
    except urllib.error.HTTPError as e:
        code, raw, hdr = e.code, e.read(), e.headers
    try: js = json.loads(raw)
    except Exception: js = {}
    sc = hdr.get("Set-Cookie") or ""
    ck = sc.split(";")[0] if sc.startswith("appsession=") else None
    return code, js, ck

def check(name, cond, info=""):
    results.append(bool(cond)); log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

if PHASE == "closed":
    c, _, _ = req(LOCAL, "GET", "/api/session/list")
    check("1a API sem login -> 401", c == 401, str(c))
    c, _, _ = req(LOCAL, "GET", "/hls/x/manifest.mpd")
    check("1b videos sem login -> 401", c == 401, str(c))
    c, _, _ = req(LOCAL, "GET", "/index.html")
    check("1c pagina continua publica", c == 200, str(c))
    c, st, _ = req(LOCAL, "GET", "/api/auth/status")
    check("1d status: precisa criar admin", st.get("needsSetup") is True and st.get("publicAccess") is False, json.dumps(st))

    c, st, _ = req(REMOTE, "POST", "/api/auth/setup", {"name": "chefe", "password": "segredo1"})
    check("2a criar admin pela rede -> recusado", c == 403, f"{c} {st.get('error')}")
    c, st, admin = req(LOCAL, "POST", "/api/auth/setup", {"name": "chefe", "password": "segredo1"})
    check("2b criar admin local", c == 200 and admin and st["user"]["admin"], str(c))
    c, st, _ = req(LOCAL, "POST", "/api/auth/setup", {"name": "outro", "password": "segredo1"})
    check("2c segundo admin -> recusado", c == 409, str(c))

    c, st, _ = req(REMOTE, "POST", "/api/auth/login", {"name": "chefe", "password": "segredo1"})
    check("3a admin entra pela rede -> recusado", c == 403, f"{c} {st.get('error')}")
    c, _, _ = req(LOCAL, "POST", "/api/auth/login", {"name": "chefe", "password": "errada"})
    check("3b senha errada -> 401", c == 401, str(c))
    c, _, admin = req(LOCAL, "POST", "/api/auth/login", {"name": "chefe", "password": "segredo1"})
    check("3c admin entra local", c == 200 and admin, str(c))

    c, st, _ = req(LOCAL, "POST", "/api/auth/users/create", {"name": "ana", "password": "senha-ana"}, admin)
    check("4a admin cria usuario", c == 200 and any(u["name"] == "ana" for u in st.get("users", [])), str(c))
    c, st, ana = req(REMOTE, "POST", "/api/auth/login", {"name": "ana", "password": "senha-ana"})
    check("4b usuario filho entra pela rede", c == 200 and ana, str(c))
    c, _, _ = req(REMOTE, "GET", "/api/session/list", cookie=ana)
    check("4c com sessao a API responde", c == 200, str(c))

    c, _, _ = req(REMOTE, "GET", "/api/auth/users", cookie=ana)
    check("5a usuario comum na tela de admin -> recusado", c in (401, 403), str(c))
    c, _, _ = req(REMOTE, "GET", "/api/auth/users", cookie=admin)
    check("5b cookie do admin usado pela rede -> recusado", c == 403, str(c))

    c, st, _ = req(REMOTE, "POST", "/api/auth/signup", {"name": "bia", "password": "senha-bia"})
    check("6a cadastro publico fechado (padrao)", c == 403, f"{c} {st.get('error')}")
    c, st, _ = req(LOCAL, "POST", "/api/auth/settings", {"allowSignup": True}, admin)
    check("6b admin libera cadastro publico", c == 200 and st.get("allowSignup") is True, str(c))
    c, st, bia = req(REMOTE, "POST", "/api/auth/signup", {"name": "bia", "password": "senha-bia"})
    check("6c visitante cria usuario pela rede", c == 200 and bia, str(c))
    req(LOCAL, "POST", "/api/auth/settings", {"allowSignup": False}, admin)
    c, _, _ = req(REMOTE, "POST", "/api/auth/signup", {"name": "cid", "password": "senha-cid"})
    check("6d admin bloqueia de novo", c == 403, str(c))

    c, st, _ = req(LOCAL, "GET", "/api/auth/users", cookie=admin)
    a = next((u for u in st.get("users", []) if u["name"] == "ana"), {})
    check("7 monitorar: ana online, endereco da rede, logins", a.get("sessions", 0) >= 1 and a.get("address") == os.environ.get("PRACTICAL_SEEN_AS", sys.argv[2]) and a.get("logins") == 1 and a.get("lastSeen", 0) > 0, json.dumps(a))

    c, st, _ = req(LOCAL, "POST", "/api/auth/users/active", {"name": "ana", "active": False}, admin)
    c1, _, _ = req(REMOTE, "GET", "/api/session/list", cookie=ana)
    c2, st2, _ = req(REMOTE, "POST", "/api/auth/login", {"name": "ana", "password": "senha-ana"})
    check("8a desativar derruba a sessao e bloqueia login", c == 200 and c1 == 401 and c2 == 403, f"{c} {c1} {c2} {st2.get('error')}")
    c, _, _ = req(LOCAL, "POST", "/api/auth/users/active", {"name": "chefe", "active": False}, admin)
    check("8b admin nao pode ser desativado", c == 400, str(c))
    req(LOCAL, "POST", "/api/auth/users/active", {"name": "ana", "active": True}, admin)
    c, _, ana = req(REMOTE, "POST", "/api/auth/login", {"name": "ana", "password": "senha-ana"})
    check("8c reativada entra de novo", c == 200 and ana, str(c))

    req(REMOTE, "POST", "/api/auth/logout", {}, ana)
    c, _, _ = req(REMOTE, "GET", "/api/session/list", cookie=ana)
    check("9 sair invalida a sessao", c == 401, str(c))

    text = open(sys.argv[3], encoding="utf-8").read()
    check("10 arquivo sem senha em texto", "segredo1" not in text and "senha-ana" not in text and '"hash"' in text)

elif PHASE == "reopen":
    c, _, admin = req(LOCAL, "POST", "/api/auth/login", {"name": "chefe", "password": "segredo1"})
    c2, _, ana = req(REMOTE, "POST", "/api/auth/login", {"name": "ana", "password": "senha-ana"})
    c3, st, _ = req(REMOTE, "POST", "/api/auth/signup", {"name": "cid", "password": "senha-cid"})
    check("11 apos reiniciar: usuarios e ajuste mantidos", c == 200 and c2 == 200 and c3 == 403, f"{c} {c2} {c3}")

else:  # public
    c, _, _ = req(REMOTE, "GET", "/api/session/list")
    c2, _, _ = req(REMOTE, "GET", "/hls/naoexiste/manifest.mpd")
    c3, st, _ = req(REMOTE, "GET", "/api/auth/status")
    check("12 acesso publico (padrao): sem login, pela rede", c == 200 and c2 != 401 and st.get("publicAccess") is True, f"{c} {c2}")
    c, _, _ = req(REMOTE, "POST", "/api/auth/login", {"name": "chefe", "password": "segredo1"})
    check("13 mesmo publico, admin so local", c == 403, str(c))

log(f"RESULTADO {PHASE}: {sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
