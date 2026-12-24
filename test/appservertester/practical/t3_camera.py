"""Testes praticos da fase 2 (Usar camera): coordenacao, nao protocolo.
Chrome sem janela com camera falsa (ferramenta dos testes de interop do repositorio)."""
import json, os, sys, time, urllib.request, urllib.error

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "Core", "WebRtc", "test", "tools"))
from browser import Browser  # noqa: E402

BASE = os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
HLS = sys.argv[1]   # pasta da biblioteca (<web>/hls)
T0 = time.time()
results = []

def log(m): print(f"[{time.time()-T0:5.1f}s] {m}", flush=True)
def check(name, cond, info=""):
    results.append(bool(cond)); log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

def http(method, path, body=None, ctype="application/json"):
    data = body.encode() if isinstance(body, str) else body
    r = urllib.request.Request(BASE + path, data=data, method=method, headers={"Content-Type": ctype} if data else {})
    try:
        with urllib.request.urlopen(r, timeout=60) as resp: return resp.status, json.loads(resp.read() or b"{}")
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read() or b"{}")
        except Exception: return e.code, {}

def sessions(): return http("GET", "/api/realtime/state")[1].get("sessions")
def camera_folders(): return sorted(d for d in os.listdir(HLS) if d.startswith("camera-"))

# --- pela API: escolha e validacao antes de abrir a camera
c, r = http("POST", "/api/start/camera", "{}")
NO_SERVER_CAMERA = r.get("state") == "no-camera"
if NO_SERVER_CAMERA:
    # servidor sem camera (ex.: Linux no WSL): so a resposta e conferida; a camera do navegador segue abaixo
    log("   servidor sem camera: casos 1 a 4 da camera do servidor pulados")
    check("1 sem camera no servidor: recusa com o proximo passo", c != 200 and r.get("next"), f"{c} {r.get('message')}")
if not NO_SERVER_CAMERA:
  check("1 escolhe a primeira camera e devolve o pedido pronto", c == 200 and r.get("next") == "connect" and r["session"]["body"].startswith("camera="),
        f"{r.get('device', {}).get('name')} anuncia {r.get('announced')}")
  c, r2 = http("POST", "/api/start/camera", json.dumps({"device": "nao-existe"}))
  check("2 camera inexistente: recusa antes de abrir", c == 404 and r2.get("state") == "not-found" and r2.get("next") == "select-device" and sessions() == 0, r2.get("message"))

  # camera do servidor ocupada por outra sessao
  body = r["session"]["body"]
  c1, s1 = http("POST", "/api/realtime/session", body, "text/plain")
  c2, s2 = http("POST", "/api/realtime/session", body, "text/plain")
  log(f"   duas sessoes da mesma camera: {c1} {s1.get('width')}x{s1.get('height')}@{s1.get('fps')} / {c2} {s2.get('error', 'ok')}")
  check("3 sessao da camera do servidor devolve os valores efetivos", c1 == 200 and s1.get("width", 0) > 0 and s1.get("fps", 0) > 0)
  for s in (s1, s2):
      if s.get("id"): http("POST", f"/api/realtime/close/{s['id']}", "", "text/plain")
  time.sleep(3)
  check("4 fechar libera (nenhuma sessao)", sessions() == 0, str(sessions()))

# --- camera do navegador, pela tela
DRIVE = r"""
(async () => {
  const wait = ms => new Promise(z => setTimeout(z, ms));
  for (let i = 0; i < 50 && !(document.querySelector('start-box') && document.querySelector('start-box').shadowRoot.getElementById('camera')); i++) await wait(100);
  const r = document.querySelector('start-box').shadowRoot;
  r.getElementById('camera').click(); await wait(4000);
  r.querySelector('input[value=browser]').checked = true;
  r.getElementById('cam-rec').checked = %REC%;
  r.getElementById('cam-start').click();
  await wait(7000);
  const box = document.querySelector('start-box');
  const out = { msg: r.getElementById('cam-msg').textContent, eff: r.getElementById('cam-eff').textContent,
                id: box.camPlayer && box.camPlayer._session ? box.camPlayer._session.id : null };
  if (out.id) {
    const s = await fetch('/api/realtime/state/' + out.id).then(x => x.json());
    out.frames = s.rtpReceived ? s.rtpReceived.frames : 0; out.recording = !!s.recording; out.receiving = !!s.receiving;
  }
  r.getElementById('cam-stop').click(); await wait(1500);
  out.after = r.getElementById('cam-msg').textContent;
  return JSON.stringify(out);
})()
"""

with Browser(extras=["--use-fake-device-for-media-stream"], url=BASE + "/index.html") as nav:
    log(f"   navegador: {nav.version()}")
    before = camera_folders()
    o = json.loads(nav.cdp.js(DRIVE.replace("%REC%", "false"), wait_for=True))
    log(f"   {o}")
    time.sleep(3)
    check("5 camera do navegador sem gravar: o servidor recebe", o.get("frames", 0) > 30 and o.get("receiving") and not o.get("recording"), f"{o.get('frames')} quadros; {o.get('eff')}")
    check("6 sem gravar: nenhuma pasta de gravacao criada", camera_folders() == before, str(camera_folders()))
    check("7 parar fecha a sessao", sessions() == 0 and "released" in o.get("after", ""), o.get("after"))

    o = json.loads(nav.cdp.js(DRIVE.replace("%REC%", "true"), wait_for=True))
    log(f"   {o}")
    time.sleep(4)
    new = [d for d in camera_folders() if d not in before]
    has_mp4 = bool(new) and os.path.exists(os.path.join(HLS, new[0], "source.mp4"))
    check("8 com gravacao: a gravacao aparece na biblioteca", o.get("recording") and has_mp4, f"{new} source.mp4={has_mp4}")
    check("9 parar fecha a sessao", sessions() == 0, str(sessions()))

log(f"RESULTADO: {sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
