"""Testes praticos da fase 4 (Criar sala): coordenacao organizador x espectador x servidor.
Dois Chrome sem janela: organizador (camera falsa) e espectador (abre o link de espectador)."""
import json, os, sys, time, urllib.request, urllib.error

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "Core", "WebRtc", "test", "tools"))
from browser import Browser  # noqa: E402

BASE = os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
T0 = time.time()
results = []
def log(m): print(f"[{time.time()-T0:5.1f}s] {m}", flush=True)
def check(name, cond, info=""):
    results.append(bool(cond)); log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

def http(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(BASE + path, data=data, method=method, headers={"Content-Type": "application/json"} if data else {})
    try:
        with urllib.request.urlopen(r, timeout=30) as resp: return resp.status, json.loads(resp.read() or b"{}")
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read() or b"{}")
        except Exception: return e.code, {}

PRE = "const R = document.querySelector('start-box').shadowRoot, B = document.querySelector('start-box'); const wait = ms => new Promise(z => setTimeout(z, ms));"
def js(nav, body): return json.loads(nav.cdp.js("(async () => { " + PRE + body + " })()", wait_for=True))

ORG_CREATE = """
for (let i = 0; i < 50 && !document.querySelector('start-box'); i++) await wait(100);
R.getElementById('room').click();
R.getElementById('room-name').value = '%NAME%';
R.getElementById('room-lobby').checked = %LOBBY%;
R.getElementById('room-create').click();
for (let i = 0; i < 50 && !B.myroom; i++) await wait(100);
return JSON.stringify({ id: B.myroom && B.myroom.id, link: R.getElementById('room-link').href, msg: R.getElementById('room-msg').textContent });
"""
ORG_PUBLISH = """
R.getElementById('room-pub').click();
for (let i = 0; i < 150 && !B.pub; i++) await wait(100);
return JSON.stringify({ ok: !!B.pub, msg: R.getElementById('room-msg').textContent });
"""
VIEWER = """
const v = B.viewPlayer, vid = R.getElementById('room-video');
let dec = 0;
if (v && v._pc) { const st = await v._pc.getStats(); for (const x of st.values()) if (x.type === 'inbound-rtp' && x.kind === 'video') dec = x.framesDecoded; }
return JSON.stringify({ msg: R.getElementById('room-msg').textContent, decoded: dec, shown: !vid.hidden, w: vid.videoWidth });
"""

def viewer_until(nav, cond, seconds):
    end = time.time() + seconds
    while True:
        o = js(nav, VIEWER)
        if cond(o) or time.time() > end: return o
        time.sleep(1)

FAKE = ["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream", "--autoplay-policy=no-user-gesture-required"]
with Browser(extras=FAKE, url=BASE + "/index.html") as org:
    time.sleep(2)
    # --- A: espectador antes da publicacao, depois ve sem recarregar
    o = js(org, ORG_CREATE.replace("%NAME%", "Sala teste").replace("%LOBBY%", "false"))
    check("1 criar sala devolve id e link de espectador (endereco da rede)", o["id"] and "?room=" in o["link"] and "127.0.0.1" not in o["link"], o["link"])
    room = o["id"]
    with Browser(extras=FAKE, url=o["link"]) as viewer:
        w = viewer_until(viewer, lambda x: "Waiting" in x["msg"], 10)
        check("2 link aberto antes da publicacao: espectador ve 'aguardando'", "Waiting for the broadcast" in w["msg"] and not w["shown"], w["msg"])
        p = js(org, ORG_PUBLISH)
        check("3 organizador publica a camera", p["ok"], p["msg"])
        w = viewer_until(viewer, lambda x: x["decoded"] > 30, 25)
        check("4 espectador passa a ver o video sem recarregar", w["decoded"] > 30 and w["shown"] and w["w"] > 0, f"{w['decoded']} quadros {w['w']}px; {w['msg']}")
        c, s = http("GET", f"/api/start/room/{room}")
        check("5 a tela do organizador ve 1 espectador ao vivo", s.get("live") and s.get("viewers") == 1, f"live={s.get('live')} viewers={s.get('viewers')}")
        # --- B: publicador sai -> fim da transmissao; a sala continua; volta
        js(org, "B.room_unpublish(); return '1';")
        w = viewer_until(viewer, lambda x: "ended" in x["msg"], 20)
        check("6 publicador sai: espectador ve o fim da transmissao", "ended" in w["msg"] and not w["shown"], w["msg"])
        c, s = http("GET", f"/api/start/room/{room}")
        check("7 a sala continua aberta", c == 200 and s.get("state") == "ended", s.get("state"))
        js(org, ORG_PUBLISH)
        w = viewer_until(viewer, lambda x: x["decoded"] > 30, 25)
        check("8 publicar de novo: o espectador volta a ver", w["decoded"] > 30, f"{w['decoded']} quadros")
        # --- credencial
        c, _ = http("POST", f"/api/start/room/{room}/end", {"token": "errado"})
        check("9 sem a credencial ninguem encerra a sala", c == 403)
        # --- C: encerrar
        js(org, "await B.room_end(); return '1';")
        w = viewer_until(viewer, lambda x: "does not exist" in x["msg"], 15)
        check("10 encerrar: espectador ve que a sala acabou", "does not exist" in w["msg"] and not w["shown"], w["msg"])
        time.sleep(2)
        _, st = http("GET", "/api/rooms/state")
        check("11 a sala sai do servidor (sem conexoes)", all(r["name"] != room for r in st.get("rooms", [])) and st.get("connections") == 0, f"connections={st.get('connections')}")

    # --- D: sala de espera
    js(org, "R.getElementById('room-new').hidden = false; return '1';")
    o = js(org, ORG_CREATE.replace("%NAME%", "Com espera").replace("%LOBBY%", "true"))
    room = o["id"]
    js(org, ORG_PUBLISH)
    with Browser(extras=FAKE, url=o["link"]) as viewer:
        w = viewer_until(viewer, lambda x: "let you in" in x["msg"], 15)
        check("12 sala de espera: espectador espera", "Waiting for the organizer" in w["msg"] and not w["shown"], w["msg"])
        time.sleep(2)
        n = js(org, "await B.room_org_tick(); const b = [...R.getElementById('room-wait').querySelectorAll('button')]; const t = R.getElementById('room-wait').textContent; if (b[0]) b[0].click(); return JSON.stringify({ t });")
        check("13 o organizador ve quem espera e admite", "is waiting" in n["t"], n["t"])
        w = viewer_until(viewer, lambda x: x["decoded"] > 30, 25)
        check("14 admitido: o video aparece", w["decoded"] > 30, f"{w['decoded']} quadros; {w['msg']}")
    js(org, "await B.room_end(); return '1';")

# --- limite de salas: o servidor diz o proximo passo
made = []
for i in range(6):
    c, r = http("POST", "/api/start/room", {"name": f"x{i}"})
    if c != 200: break
    made.append(r)
check("15 no limite: recusa com o proximo passo", c == 503 and r.get("next") == "end-a-room", f"{len(made)} criadas; {r.get('message')}")
for r in made: http("POST", f"/api/start/room/{r['id']}/end", {"token": r["organizer"]["token"]})
time.sleep(1)
c, r = http("POST", "/api/start/room", {"name": "depois"})
check("16 encerrar libera a vaga", c == 200, r.get("state"))
if c == 200: http("POST", f"/api/start/room/{r['id']}/end", {"token": r["organizer"]["token"]})

log(f"RESULTADO: {sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
