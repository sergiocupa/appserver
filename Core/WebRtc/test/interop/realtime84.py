#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 8.4: codificacao ao vivo -> navegador. O mesmo video marcado da 8.3 (numero de 12 bits
#  desenhado em cada quadro), mas o servidor decodifica e codifica de novo em H.264 (sessao com
#  "mode=live", ou o arquivo com quadros B, que agora vai recodificado em vez de recusado). Tres
#  rodadas, cada uma com o seu Chrome:
#   - recodifica: o arquivo com quadros B, direto em loopback. Confere o mesmo que a 8.3: o CRC de
#     cada quadro recebido e o que o servidor codificou e mandou; os numeros mostrados andam de 1
#     em 1, a ~30 qps, sem pulo, e o video da a volta.
#   - apagao: pelo proxy UDP, nada do servidor chega ao Chrome por 1,5 s (mais que o historico de
#     reenvio, 1 s: o NACK nao recupera, o Chrome tem de pedir quadro-chave). Confere: o pedido foi
#     atendido com IDR em ate 1 quadro + folga de codificacao depois de chegar (o RTT de loopback
#     soma ~0); o congelamento e o apagao mais pouco, muito menor que o IDR periodico (10 s);
#     nenhum quadro estragado; de volta a ~30 qps no fim.
#   - banda: pelo proxy, a volta (servidor -> Chrome) limitada a LIMITE bit/s com fila de 150 ms,
#     de 4 a 11 s. Confere, pela taxa que o servidor publica a cada 250 ms: o bitrate do
#     codificador desce para baixo do limite (e antes estava bem acima), os quadros continuam
#     chegando no limite, e o bitrate volta a subir depois.
#  uso: python realtime84.py [--round recodifica|apagao|banda]   (77 sem navegador)

import argparse, collections, json, os, select, shutil, socket, statistics, subprocess, sys, threading, time, urllib.error, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import realtime83 as A                                         # noqa: E402
from browser import Browser, find_browser, Failure       # noqa: E402

PORT = A.PORT
RES = A.RES
LIBRARY = os.path.join(RES, "realtime84-library")
VIDEO, VIDEO_B = "teste84", "teste84b"
FPS = A.FPS
GOP_S = 10                                                   # RT_GOP_S do servidor (realtime_controller.c)
BLACKOUT = (3.5, 5.0)
BANDWIDTH = (4.0, 11.0)
LIMIT = 700000

# a pagina da 8.3, devolvendo tambem o instante de cada quadro mostrado
JS = A.JS.replace("  pc.close();\n", "  r.instants = shown.map(m => m[1]);\n  pc.close();\n", 1)
# a vaga so e liberada depois que a thread ao vivo termina o quadro em curso: espera a vaga (ate 5 s)
JS = JS.replace("  r.overall = (await api('state')).j;\n",
                "  const closed = performance.now();\n"
                "  await wait(async () => { r.overall = (await api('state')).j; return r.overall && r.overall.sessions === 0 && r.overall.liveConnections === 0; }, 5000);\n"
                "  r.releasedMs = Math.round(performance.now() - closed);\n", 1)
assert "r.instants" in JS and "r.releasedMs" in JS


class Proxy84(A.Proxy):
    """O proxy da 8.3 com dois modos so na volta (servidor -> Chrome): apagao (descarta tudo
    entre 'de' e 'ate') ou banda (fila com vazao 'limite' bit/s e no maximo 150 ms de espera
    entre 'de' e 'ate'; o que passa disso e descartado, como num roteador)."""

    def __init__(self, target, mode, de_, until, limit=0):
        super().__init__(target, 0.0, de_, until)
        self.mode, self.limit = mode, limit
        self.queue = collections.deque()                      # (instante de saida, dados)
        self.free = 0.0
        self.ct.update({"turn_queue_full": 0, "turn_bytes_limited": 0})

    def inside(self):
        if self.t0 is None: return False
        t = time.monotonic() - self.t0
        return self.de_ <= t < self.until

    def run(self):
        while not self.stop_fn:
            now = time.monotonic()
            while self.queue and self.queue[0][0] <= now:
                _, d = self.queue.popleft()
                if self.client: self.c.sendto(d, self.client)
            wait_for = 0.2 if not self.queue else max(0.0, min(0.2, self.queue[0][0] - now))
            pr, _, _ = select.select([self.c, self.s], [], [], wait_for)
            for sk in pr:
                try:
                    d, de_ = sk.recvfrom(65536)
                except OSError:
                    continue
                if sk is self.c:
                    self.client = de_
                    if self.t0 is None: self.t0 = time.monotonic()
                    self.ct["forward"] += 1
                    self.s.sendto(d, self.target)
                elif self.client:
                    self.ct["lap"] += 1
                    if not self.inside():
                        if self.queue: self.queue.append((0.0, d))   # mantem a ordem atras da fila
                        else: self.c.sendto(d, self.client)
                        continue
                    if self.mode == "blackout":
                        self.ct["return_lost"] += 1
                        continue
                    t = time.monotonic()
                    self.free = max(self.free, t)
                    if self.free - t > 0.150:
                        self.ct["turn_queue_full"] += 1
                        continue
                    self.free += len(d) * 8.0 / self.limit
                    self.ct["turn_bytes_limited"] += len(d)
                    self.queue.append((self.free, d))


def post(route, body):
    req = urllib.request.Request("http://127.0.0.1:%d/api/realtime/%s" % (PORT, route), data=body.encode(), method="POST")
    try:
        with urllib.request.urlopen(req, timeout=20) as x:
            return x.status, json.loads(x.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode("utf-8", "replace") or "null")


def get(route):
    try:
        with urllib.request.urlopen("http://127.0.0.1:%d/api/realtime/%s" % (PORT, route), timeout=5) as x:
            return json.loads(x.read().decode("utf-8"))
    except (OSError, ValueError):
        return None


def session_with_proxy(body, mode, de_, until, limit=0):
    st, j = post("session", body)
    if st != 200 or not j or not j.get("ok"):
        raise RuntimeError("session: %s %s" % (st, j))
    sid, target = j["id"], None
    for _ in range(30):
        for c in (get("candidates/%d" % sid) or {}).get("candidates", []):
            p = c.split()
            if len(p) > 5 and p[2].lower() == "udp" and ":" not in p[4]:
                target = (p[4], int(p[5])); break
        if target: break
        time.sleep(0.1)
    if not target:
        raise RuntimeError("the server did not announce an IPv4 candidate")
    px = Proxy84(target, mode, de_, until, limit)
    px.start()
    return sid, j, px


class Probe(threading.Thread):
    """estado/<id> a cada 250 ms: (t desde o primeiro pacote no proxy, taxa da conexao, bitrate do
    codificador, quadros mandados)."""

    def __init__(self, sid, px):
        super().__init__(daemon=True)
        self.sid, self.px, self.stop_fn, self.samples = sid, px, False, []

    def run(self):
        while not self.stop_fn:
            j = get("state/%d" % self.sid)
            if j and j.get("ok") and self.px.t0 is not None:
                v = (j.get("video") or {})
                a = v.get("live") or {}
                self.samples.append((round(time.monotonic() - self.px.t0, 2), j.get("rateBps"), a.get("encoderRateBps"), v.get("frames")))
            time.sleep(0.25)


def run_chrome(browser, role, seconds, video, sid, proxy_port):
    js = (JS.replace("%ROLE%", json.dumps(role)).replace("%SECONDS%", str(seconds)).replace("%VIDEO%", video)
            .replace("%SESSION%", str(sid)).replace("%PROXY%", str(proxy_port)))
    try:
        with Browser(browser, extras=["--allow-loopback-in-peer-connection"], url="http://127.0.0.1:%d/" % PORT) as nav:
            r = nav.cdp.js(js)
            r = r if isinstance(r, dict) else {"role": role, "error": "result: %r" % (r,)}
            r["console"] = nav.cdp.errors_list()[:5]
    except (Failure, OSError) as e:
        r = {"role": role, "error": str(e)}
    return r


def longest_stall(instants):
    """(maior intervalo entre quadros mostrados em s, instante do quadro antes dele em s desde o primeiro)"""
    if len(instants) < 2: return 0.0, 0.0
    i = max(range(1, len(instants)), key=lambda k: instants[k] - instants[k - 1])
    return (instants[i] - instants[i - 1]) / 1000.0, (instants[i - 1] - instants[0]) / 1000.0


def common_base(r, errors_list, expected_live=True):
    if r.get("error"):
        errors_list.append(r["error"]); return None
    if not r.get("didConnect"):
        errors_list.append("Chrome did not connect"); return None
    c, m = r.get("crc") or {}, r.get("shown") or {}
    if c.get("different", 1) != 0:
        errors_list.append("CRC: %s frames different from what the server encoded %s" % (c.get("different"), c.get("examples")))
    if m.get("outOfOrder", 1) or m.get("duplicates", 1):
        errors_list.append("frames out of order or repeated: %s" % json.dumps(m))
    v = ((r.get("server") or {}).get("video")) or {}
    a = v.get("live") or {}
    if expected_live and v.get("mode") != "live":
        errors_list.append("the session did not go live: %s" % json.dumps(v))
    if a.get("wrongSize"):
        errors_list.append("decoded frames outside the size: %s" % a.get("wrongSize"))
    g = r.get("overall") or {}
    if g.get("sessions") != 0 or g.get("liveConnections") != 0:
        errors_list.append("after closing: %s" % json.dumps(g))
    return v, a


def reencode_round(nav):
    st, j = post("session", "video=" + VIDEO_B)
    if st != 200 or not j or j.get("mode") != "live":
        return {"session": [st, j]}, ["the video with B frames did not open live: %s %s" % (st, j)]
    # a pagina cria a propria sessao; esta fica sem conexao e fecha sozinha (fecha aqui)
    post("close/%d" % j["id"], "")
    seconds = 10
    r = run_chrome(nav, "chrome", seconds, VIDEO_B, 0, 0)
    errors_list = []
    va = common_base(r, errors_list)
    if va:
        c, m, ib = r.get("crc") or {}, r.get("shown") or {}, r.get("inbound") or {}
        if c.get("same", 0) < (seconds - 2) * FPS:
            errors_list.append("CRC: only %s frames checked" % c.get("same"))
        if m.get("jumps", 1):
            errors_list.append("frames skipped in loopback: %s" % json.dumps(m))
        if not (FPS - 3 <= (m.get("qps") or 0) <= FPS + 3):
            errors_list.append("frames shown at %s fps" % m.get("qps"))
        if m.get("laps", 0) < 1:
            errors_list.append("the video did not wrap to the start")
        if r.get("resolution") != "%dx%d" % (A.L, A.A):
            errors_list.append("resolution %s" % r.get("resolution"))
        if ib.get("dropped") or ib.get("lost"):
            errors_list.append("Chrome decoder: %s" % json.dumps(ib))
    return r, errors_list


def blackout_round(nav):
    seconds = 12
    sid, j, px = session_with_proxy("video=%s&mode=live" % VIDEO, "blackout", BLACKOUT[0], BLACKOUT[1])
    r = run_chrome(nav, "chrome", seconds, VIDEO, sid, px.port)
    px.close_fn()
    r["proxy"] = px.ct
    errors_list = []
    va = common_base(r, errors_list)
    if va:
        v, a = va
        stopped, where = longest_stall(r.get("instants") or [])
        window = BLACKOUT[1] - BLACKOUT[0]
        r["stopped"] = {"maxS": round(stopped, 3), "afterS": round(where, 2), "blackoutS": window, "gopS": GOP_S}
        lat_max = (a.get("keyLatencyMaxUs") or 0) / 1000.0
        frame_ms = 1000.0 / FPS
        if not px.ct["return_lost"]:
            errors_list.append("the blackout did not happen: %s" % px.ct)
        if not a.get("requestsServed"):
            errors_list.append("no key frame request served: %s" % json.dumps(a))
        elif lat_max > frame_ms + 40:
            errors_list.append("key request -> IDR sent within %.1f ms (limit: 1 frame, %.1f ms, + 40 of encoding)" % (lat_max, frame_ms))
        if stopped > window + 1.0:
            errors_list.append("froze %.2f s (blackout of %.1f s; limit blackout + 1 s, the periodic IDR is every %d s)" % (stopped, window, GOP_S))
        if (r.get("shown") or {}).get("qpsEnd", 0) < FPS - 3:
            errors_list.append("did not return to %d fps at the end: %s" % (FPS, (r.get("shown") or {}).get("qpsEnd")))
    return r, errors_list


def bandwidth_round(nav):
    seconds = 15
    sid, j, px = session_with_proxy("video=%s&mode=live" % VIDEO, "bandwidth", BANDWIDTH[0], BANDWIDTH[1], LIMIT)
    probe = Probe(sid, px)
    probe.start()
    r = run_chrome(nav, "chrome", seconds, VIDEO, sid, px.port)
    probe.stop_fn = True
    probe.join(2)
    px.close_fn()
    r["proxy"] = px.ct
    r["samples"] = probe.samples
    errors_list = []
    va = common_base(r, errors_list)
    if va:
        am = [x for x in probe.samples if x[2]]
        before = [x[2] for x in am if 2.5 <= x[0] < BANDWIDTH[0]]
        limited = [x[2] for x in am if BANDWIDTH[0] + 3.0 <= x[0] < BANDWIDTH[1]]
        after = [x[2] for x in am if BANDWIDTH[1] + 2.0 <= x[0]]
        measured = lambda xs: statistics.median(xs) if xs else None
        r["encoder"] = {"before": measured(before), "limited": measured(limited), "maxLimited": max(limited) if limited else None, "after": max(after) if after else None, "limit": LIMIT}
        if not before or not limited or not after:
            errors_list.append("not enough server samples: %s" % r["encoder"])
        else:
            if measured(before) < 2 * LIMIT:
                errors_list.append("before the limit the encoder was already at %d bit/s (it must be well above %d for the proof to count)" % (measured(before), LIMIT))
            if measured(limited) > LIMIT:
                errors_list.append("with the return limited to %d bit/s, the encoder stayed at %d (median from %.0f to %.0f s)" % (LIMIT, measured(limited), BANDWIDTH[0] + 3, BANDWIDTH[1]))
            if max(after) < 1.3 * measured(limited):
                errors_list.append("after the limit the bitrate did not rise again: %d (at the limit %d)" % (max(after), measured(limited)))
        instant = r.get("instants") or []
        if instant:
            t0 = instant[0]
            # o relogio da pagina e o do proxy nao sao o mesmo: a janela conferida fica no meio do limite
            at_limit = [t for t in instant if (BANDWIDTH[0] + 3.5) * 1000 <= t - t0 < (BANDWIDTH[1] - 0.5) * 1000]
            qps = len(at_limit) / (BANDWIDTH[1] - BANDWIDTH[0] - 4.0)
            r["qpsAtLimit"] = round(qps, 1)
            if qps < FPS * 0.6:
                errors_list.append("at the limit only %.1f fps arrived" % qps)
    return r, errors_list


ROUNDS = {"reencodes": reencode_round, "blackout": blackout_round, "bandwidth": bandwidth_round}


def main():
    global BLACKOUT
    ap = argparse.ArgumentParser()
    ap.add_argument("--round", dest="round_", choices=sorted(ROUNDS))
    ap.add_argument("--browser")
    ap.add_argument("--blackout", type=float, help="blackout duration in s (default %.1f)" % (BLACKOUT[1] - BLACKOUT[0]))
    a = ap.parse_args()
    if a.blackout:
        BLACKOUT = (BLACKOUT[0], BLACKOUT[0] + a.blackout)
    if not find_browser(a.browser):
        print("browser not found")
        return 77
    if not os.path.isfile(A.SERVER):
        print("missing %s (build appservertester in Release)" % A.SERVER)
        return 1
    if not A.free_port(PORT):
        print("port %d is already in use (an appservertester open?)" % PORT)
        return 1
    os.makedirs(RES, exist_ok=True)
    shutil.rmtree(LIBRARY, ignore_errors=True)
    A.generate_video(os.path.join(LIBRARY, VIDEO, "source.mp4"))
    A.generate_video(os.path.join(LIBRARY, VIDEO_B, "source.mp4"), bframes=2)
    env = dict(os.environ, REALTIME_VIDEO_LIBRARY=LIBRARY)
    log = open(os.path.join(RES, "realtime84-server.log"), "w")
    srv = subprocess.Popen([A.SERVER], cwd=os.path.dirname(A.SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    failures = []
    try:
        if not A.wait_server():
            print("appservertester did not answer on /api/realtime/state")
            return 1
        for name in ([a.round_] if a.round_ else ["reencodes", "blackout", "bandwidth"]):
            try:
                r, errors_list = ROUNDS[name](a.browser)
            except (RuntimeError, OSError) as e:
                r, errors_list = {"error": str(e)}, [str(e)]
            with open(os.path.join(RES, "realtime84-%s.json" % name), "w", encoding="utf-8") as f:
                json.dump(r, f, ensure_ascii=False, indent=1)
            v = ((r.get("server") or {}).get("video")) or {}
            vv = v.get("live") or {}
            c, m = r.get("crc") or {}, r.get("shown") or {}
            print("%-10s %s  CRC %s/%s, shown %s at %s fps (end %s, skips %s), encoder %s, key requested->IDR max %.1f ms (%s served), stall %s, rate %s, proxy %s" % (
                name, "OK" if not errors_list else "FAILED", c.get("same"), c.get("receivedCount"), m.get("frames"), m.get("qps"), m.get("qpsEnd"), m.get("jumps"),
                vv.get("encoder"), (vv.get("keyLatencyMaxUs") or 0) / 1000.0, vv.get("requestsServed"), r.get("stopped"), r.get("encoder"), r.get("proxy")), flush=True)
            failures += ["%s: %s" % (name, e) for e in errors_list]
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
