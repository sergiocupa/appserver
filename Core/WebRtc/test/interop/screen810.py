#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.10: a tela de WebRTC do appservertester com o servidor de verdade. Abre a pagina do
#  appservertester no Chrome, escolhe a sessao (o video de teste, numa biblioteca propria pelo
#  REALTIME_VIDEO_LIBRARY -- a lista de sessoes do usuario nao e tocada: a opcao e posta so na pagina),
#  o formato "WebRTC" e cada modo, e aperta o botao da tela. Confere, em cada modo:
#   - o video toca (recepcao: quadros decodificados andando, na resolucao do servidor -- 640x360, ou
#     1280x360 na composicao; camera: a previa local e a gravacao no servidor);
#   - as metricas da tela batem com as da conexao, lidas aqui direto do RTCPeerConnection da tela:
#     codec, resolucao, quadros/s (+-3), taxa (+-35% da medida aqui no mesmo intervalo), RTT
#     (+-5 ms) e perda; nenhuma constante (o texto antigo "FORWARD_DIRECT", "30 FPS" fixo);
#   - as do servidor batem com as da conexao: quadros mandados >= decodificados, a diferenca
#     pequena; na camera, quadros gravados ~ quadros mandados;
#   - encerrar fecha a sessao no servidor.
#  uso: python screen810.py [--mode server-source|server-live|server-composition|camera] [--seconds 8]   (77 sem navegador)

import argparse, json, os, re, shutil, subprocess, sys, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import realtime83, realtime85                                    # noqa: E402

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
LIBRARY = os.path.join(RES, "screen810-library")
VIDEO = "t810"
MODES = ("server-source", "server-live", "server-composition", "camera")

PREPARE = r"""
(async () => {
  const end = performance.now() + 15000;
  let vp = null;
  while (performance.now() < end) { vp = document.querySelector('video-player'); if (vp && vp.shadowRoot && vp.session_select && vp.protocol_select) break; await new Promise(z => setTimeout(z, 100)); }
  if (!vp || !vp.session_select) return {error: 'no video-player on the page'};
  window.vp = vp;
  /* a sessao de teste: so na pagina (a lista do usuario nao muda) */
  const o = document.createElement('option'); o.value = %VIDEO%; o.textContent = 'teste 8.10'; vp.session_select.appendChild(o); vp.session_select.value = %VIDEO%;
  vp.protocol_select.value = 'webrtc'; vp.protocol_select.dispatchEvent(new Event('change'));
  return {groupVisible: !vp.shadowRoot.querySelector('#webrtc-group').hidden, button: vp.frag_start_btn.textContent};
})()
"""

START_JS = r"""
(async () => {
  const vp = window.vp;
  vp.webrtc_rx_mode.value = %MODE%; vp.webrtc_rx_mode.dispatchEvent(new Event('change'));
  const b = vp.frag_start_btn;
  if (b.disabled) await vp.on_frag_start(); else b.click();
  const end = performance.now() + 20000;
  while (performance.now() < end && !(vp.webrtc_status_badge.textContent === 'Session Active' || vp.webrtc_status_badge.textContent === 'Error')) await new Promise(z => setTimeout(z, 100));
  return {badge: vp.webrtc_status_badge.textContent, status: vp.status_field.textContent, session: vp._webrtc_session || null, buttonDisabled: b.disabled};
})()
"""

# mede aqui, direto da conexao da tela, no mesmo intervalo que a tela usa; e le a tela
MEASURE_JS = r"""
(async () => {
  const vp = window.vp, pc = vp.pc;
  if (!pc) return {error: 'a screen no has connection'};
  const sending = %SENDING%;
  const le = async () => { const st = await pc.getStats(); const o = {codecs: {}}; st.forEach(r => {
      if (r.type === 'codec') o.codecs[r.id] = r.mimeType;
      if (r.type === (sending ? 'outbound-rtp' : 'inbound-rtp') && r.kind === 'video') o.v = r;
      if (r.type === 'candidate-pair' && r.nominated && r.state === 'succeeded') o.par = r;
      if (sending && r.type === 'remote-inbound-rtp' && r.kind === 'video') o.remote = r; }); return o; };
  const a = await le();
  const q0 = vp.video.getVideoPlaybackQuality ? vp.video.getVideoPlaybackQuality().totalVideoFrames : 0;
  await new Promise(z => setTimeout(z, 3000));
  const b = await le();
  /* o servidor agora, no mesmo instante (o da tela e de ate 1 s atras) */
  const srvNow = await fetch('/api/realtime/state/' + vp._webrtc_id, {cache: 'no-store'}).then(r => r.json()).catch(() => null);
  const q1 = vp.video.getVideoPlaybackQuality ? vp.video.getVideoPlaybackQuality().totalVideoFrames : 0;
  const v = b.v || {};
  const bytes = sending ? 'bytesSent' : 'bytesReceived';
  return {
    hud: vp.shadowRoot.querySelector('#webrtc-metrics-text').textContent,
    srvText: vp.shadowRoot.querySelector('#webrtc-server-text').textContent,
    metrics: vp._webrtc_metrics ? Object.assign({}, vp._webrtc_metrics, {server: undefined}) : null,
    server: srvNow,
    here: {codec: b.codecs[v.codecId] || null, width: v.frameWidth || null, height: v.frameHeight || null, fps: v.framesPerSecond ?? null,
           kbps: a.v && b.v ? (b.v[bytes] - a.v[bytes]) * 8 / (b.v.timestamp - a.v.timestamp) : null,
           rttMs: sending ? (b.remote && b.remote.roundTripTime !== undefined ? b.remote.roundTripTime * 1000 : (b.par ? b.par.currentRoundTripTime * 1000 : null)) : (b.par ? b.par.currentRoundTripTime * 1000 : null),
           decoded: v.framesDecoded ?? null, receivedCount: v.framesReceived ?? null, sentCount: v.framesSent ?? null, lost: v.packetsLost ?? null},
    video: {width: vp.video.videoWidth, height: vp.video.videoHeight, time: vp.video.currentTime, framesPlayed: q1 - q0, paused: vp.video.paused}
  };
})()
"""

SHUTDOWN = r"""
(async () => { const vp = window.vp; const id = vp._webrtc_id; vp.frag_start_btn.disabled ? await vp.on_frag_start() : vp.frag_start_btn.click();
  const end = performance.now() + 10000; while (performance.now() < end && (vp._webrtc_active || vp.webrtc_status_badge.textContent !== 'Ended')) await new Promise(z => setTimeout(z, 100));
  return {badge: vp.webrtc_status_badge.textContent, isActive: !!vp._webrtc_active, id}; })()
"""


def http(route):
    with urllib.request.urlopen("http://127.0.0.1:%d/api/%s" % (PORT, route), timeout=5) as r:
        return json.loads(r.read().decode("utf-8"))


def num(txt, default_value):
    m = re.search(default_value, txt)
    return float(m.group(1)) if m else None


def check(mode, ini, m, end):
    errors_list = []
    if ini.get("badge") != "Session Active":
        return ["the screen did not connect: %s" % json.dumps(ini, ensure_ascii=False)]
    if m.get("error"):
        return [m["error"]]
    hud, heat, mt, srv = m["hud"], m["here"], m.get("metrics") or {}, m.get("server") or {}
    if "FORWARD_DIRECT" in hud or "Encoders" in hud:
        errors_list.append("the HUD still has the constant text: %s" % hud)
    expected_value = "1280x360" if mode == "server-composition" else "640x360"
    sending = mode == "camera"
    # o HUD
    h_fps, h_kbps, h_rtt, h_loss = num(hud, r"(\d+) qps"), num(hud, r"(\d+) kbit/s"), num(hud, r"RTT ([\d.]+) ms"), num(hud, r"loss ([\d.]+)%")
    h_res = re.search(r"(\d+x\d+)", hud)
    if not hud.startswith(heat["codec"].replace("video/", "") if heat["codec"] else "?"):
        errors_list.append("HUD codec (%s) is not the connection's (%s)" % (hud, heat["codec"]))
    if not h_res or h_res.group(1) != "%sx%s" % (heat["width"], heat["height"]):
        errors_list.append("HUD resolution %s, connection %sx%s" % (h_res.group(1) if h_res else None, heat["width"], heat["height"]))
    if not sending and "%sx%s" % (heat["width"], heat["height"]) != expected_value:
        errors_list.append("the connection receives %sx%s (expected %s)" % (heat["width"], heat["height"], expected_value))
    if h_fps is None or heat["fps"] is None or abs(h_fps - heat["fps"]) > 3:
        errors_list.append("HUD frames/s %s, connection %s" % (h_fps, heat["fps"]))
    if h_kbps is None or not heat["kbps"] or abs(h_kbps - heat["kbps"]) > 0.35 * heat["kbps"]:
        errors_list.append("HUD rate %s kbit/s, measured here %.0f" % (h_kbps, heat["kbps"] or 0))
    if heat["rttMs"] is not None and (h_rtt is None or abs(h_rtt - heat["rttMs"]) > 5):
        errors_list.append("HUD RTT %s ms, connection %.1f" % (h_rtt, heat["rttMs"]))
    if not sending and (h_loss is None or (heat["lost"] or 0) == 0 and h_loss > 0):
        errors_list.append("HUD loss %s%%, lost on the connection %s" % (h_loss, heat["lost"]))
    # o video toca
    if not sending:
        if m["video"]["framesPlayed"] < 45 or m["video"]["paused"] or "%dx%d" % (m["video"]["width"], m["video"]["height"]) != expected_value:
            errors_list.append("the screen video does not play: %s" % m["video"])
        v = srv.get("video") or {}
        if not v.get("frames") or v["frames"] < (heat["decoded"] or 0) or v["frames"] - (heat["decoded"] or 0) > 45:
            errors_list.append("server sent %s frames, the screen decoded %s" % (v.get("frames"), heat["decoded"]))
        if (srv.get("rttUs") or 0) <= 0 or abs(srv["rttUs"] / 1000 - (heat["rttMs"] or 0)) > 10:
            errors_list.append("server RTT %s us, screen %s ms" % (srv.get("rttUs"), heat["rttMs"]))
    else:
        g = srv.get("recording") or {}
        if m["video"]["framesPlayed"] < 30:
            errors_list.append("the camera preview does not play: %s" % m["video"])
        if not g.get("recorded") or abs(g["recorded"] - (heat["sentCount"] or 0)) > 45:
            errors_list.append("server recorded %s frames, the screen sent %s" % (g.get("recorded"), heat["sentCount"]))
    if "Server:" not in m.get("srvText", ""):
        errors_list.append("the server line on the screen is empty: %s" % m.get("srvText"))
    if end.get("active") or end.get("badge") != "Ended":
        errors_list.append("ending did not end: %s" % end)
    return errors_list


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--mode", choices=MODES)
    ap.add_argument("--seconds", type=int, default=8)
    a = ap.parse_args()
    nav = find_browser(a.browser)
    if not nav:
        print("browser not found"); return 77
    if not os.path.exists(SERVER):
        print("without", SERVER); return 1
    if not realtime83.free_port(PORT):
        print("port %d is busy (another appservertester?)" % PORT); return 1
    os.makedirs(RES, exist_ok=True)
    shutil.rmtree(LIBRARY, ignore_errors=True)
    realtime83.generate_video(os.path.join(LIBRARY, VIDEO, "source.mp4"), 0)
    realtime85.generate_camera(); realtime85.generate_microphone()
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "screen810-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    failures, results = [], {}
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer"); return 1
        with Browser(nav, camera_y4m=realtime85.CAMERA, microphone_wav=realtime85.MICROPHONE,
                       extras=["--allow-loopback-in-peer-connection", "--autoplay-policy=no-user-gesture-required"], url="http://127.0.0.1:%d/" % PORT) as n:
            p = n.cdp.js(PREPARE.replace("%VIDEO%", json.dumps(VIDEO)))
            print("[%s] screen: %s" % (time.strftime("%H:%M:%S"), p), flush=True)
            if not p or p.get("error") or not p.get("groupVisible"):
                failures.append("the screen did not open the WebRTC group: %s" % p)
            for mode in [x for x in MODES if not a.mode or x == a.mode]:
                print("[%s] %s" % (time.strftime("%H:%M:%S"), mode), flush=True)
                ini = n.cdp.js(START_JS.replace("%MODE%", json.dumps(mode)))
                time.sleep(max(1, a.seconds - 3))
                m = n.cdp.js(MEASURE_JS.replace("%SENDING%", "true" if mode == "camera" else "false")) if ini.get("badge") == "Session Active" else {"error": "did not connect"}
                end = n.cdp.js(SHUTDOWN)
                time.sleep(1.5)
                geral = http("realtime/state")
                if geral.get("sessions"):
                    failures.append("%s: %d sessions open on the server after ending" % (mode, geral["sessions"]))
                errors_list = check(mode, ini, m, end)
                results[mode] = {"begin": ini, "measurement": m, "end": end}
                print("%-19s %s %s | %s" % (mode, "OK" if not errors_list else "FAILED", m.get("hud") if isinstance(m, dict) else m, (m.get("srvText") if isinstance(m, dict) else "")), flush=True)
                failures += ["%s: %s" % (mode, e) for e in errors_list]
            failures += ["console: %s" % c for c in n.cdp.errors_list()[:3] if "favicon" not in c]
    except (Failure, OSError) as e:
        failures.append("excecao: %s" % e)
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
        log.close()
    with open(os.path.join(RES, "screen810.json"), "w", encoding="utf-8") as f:
        json.dump(results, f, ensure_ascii=False, indent=1)
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
