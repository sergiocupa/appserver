#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Teste de tela: a pagina do servidor de teste num navegador de verdade, sem janela (RELEASE.html,
#  item 2.4.3). Prepara um video pelas rotas, abre a pagina, e pela interface -- os botoes da
#  biblioteca -- toca em HLS, em DASH e em DASH VP9, conferindo que o video anda, que tem imagem e
#  que a pausa e a busca respondem. Exclui videos pela biblioteca e confere as pastas reais
#  da copia temporaria. Qualquer erro no console ou excecao da pagina e falha.
#
#  O navegador e o Edge ou o Chrome ja instalados, comandados pelo protocolo de depuracao (CDP)
#  por um cliente WebSocket minimo daqui mesmo: nada para instalar. Sem navegador, o teste diz
#  que nao rodou e sai com 77 (o codigo de "pulado" do CTest).
#
#  uso: python screen.py [--bin <pasta>] [--workdir <pasta>] [--port N] [--browser <exe>]

import argparse, base64, json, os, re, shutil, socket, struct, subprocess, sys, time, http.client
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from server import Server, Scoreboard, Failure, generate_source, default_bin, default_prepbench, ROOT
from cut_source import generate_cut_source

BROWSERS = [r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe", r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
               r"C:\Program Files\Google\Chrome\Application\chrome.exe", "/usr/bin/chromium", "/usr/bin/chromium-browser",
               "/usr/bin/google-chrome", "/usr/bin/microsoft-edge"]

# ---- WebSocket minimo (RFC 6455): o que o CDP precisa -- texto, mascara do cliente, 64 bits ----
class WS:
    def __init__(self, url, elapsed=30):
        hp, path = url[len("ws://"):].split("/", 1)
        host, port = hp.split(":")
        self.s = socket.create_connection((host, int(port)), timeout=elapsed)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET /%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, hp, key)).encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            b = self.s.recv(4096)
            if not b: raise Failure("WebSocket: connection closed during the handshake")
            resp += b
        if b" 101 " not in resp.split(b"\r\n")[0]: raise Failure("WebSocket recusado: %r" % resp[:200])
        self.buf = resp.split(b"\r\n\r\n", 1)[1]
        self.parts, self.opcode = [], 0

    def _send_frame(self, opcode, data):
        n = len(data)
        hdr = bytes([0x80 | opcode]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536
                                       else bytes([0x80 | 127]) + struct.pack(">Q", n))
        mask = os.urandom(4)
        self.s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def send_msg(self, text_):
        self._send_frame(1, text_.encode("utf-8"))

    def _ensure(self, n):
        # Timeout nao consome bytes. drena() usa 50ms: o quadro pode estar pela metade.
        while len(self.buf) < n:
            b = self.s.recv(65536)
            if not b: raise Failure("WebSocket: connection closed")
            self.buf += b

    def _frame(self):
        self._ensure(2)
        b0, b1 = self.buf[:2]
        if b0 & 0x70 or b1 & 0x80: raise Failure("WebSocket: invalid frame from the browser")
        n, pos = b1 & 0x7f, 2
        if n == 126:
            self._ensure(4); n, pos = struct.unpack(">H", self.buf[2:4])[0], 4
        elif n == 127:
            self._ensure(10); n, pos = struct.unpack(">Q", self.buf[2:10])[0], 10
        if (b0 & 0x0f) >= 8 and (not b0 & 0x80 or n > 125):
            raise Failure("WebSocket: invalid control frame")
        self._ensure(pos + n)
        data, self.buf = self.buf[pos:pos + n], self.buf[pos + n:]
        return b0, data

    def receive(self):
        while True:
            b0, data = self._frame()
            op = b0 & 0x0f
            if op == 8: raise Failure("WebSocket: the browser closed")
            if op == 9:
                self._send_frame(10, data)
                continue
            if op == 10: continue
            if op == 1:
                if self.opcode: raise Failure("WebSocket: message interrupted a fragmented one")
                self.opcode = op
            elif op != 0 or not self.opcode:
                raise Failure("WebSocket: invalid continuation or opcode")
            self.parts.append(data)
            if b0 & 0x80:
                text_ = b"".join(self.parts).decode("utf-8", "replace")
                self.parts, self.opcode = [], 0
                return text_


class CDP:
    def __init__(self, ws):
        self.ws, self.n, self.events_list = ws, 0, []

    def call(self, method, **params):
        self.n += 1; mine = self.n
        if os.environ.get("CDP_TRACE"): print("CDP >", mine, method, flush=True)
        self.ws.send_msg(json.dumps({"id": mine, "method": method, "params": params}))
        while True:
            try:
                m = json.loads(self.ws.receive())
            except socket.timeout as e:
                raise Failure("CDP: timeout waiting for %s (last events: %s)" % (method, [x.get("method", x.get("id")) for x in self.events_list[-4:]])) from e
            if m.get("id") == mine:
                if "error" in m: raise Failure("%s: %s" % (method, m["error"]))
                if os.environ.get("CDP_TRACE"): print("CDP <", mine, method, flush=True)
                return m.get("result", {})
            self.events_list.append(m)
            if m.get("method") == "Page.javascriptDialogOpening":
                self.n += 1
                self.ws.send_msg(json.dumps({"id": self.n, "method": "Page.handleJavaScriptDialog", "params": {"accept": False}}))
                raise Failure("dialogo inesperado: " + m.get("params", {}).get("message", ""))

    def js(self, expr, wait_for=True):
        r = self.call("Runtime.evaluate", expression=expr, awaitPromise=wait_for, returnByValue=True)
        if "exceptionDetails" in r: raise Failure("JS: %s" % json.dumps(r["exceptionDetails"])[:400])
        return r.get("result", {}).get("value")

    def errors_list(self):
        """erros do console e excecoes da pagina recebidos ate agora"""
        out = []
        for m in self.events_list:
            if m.get("method") == "Runtime.exceptionThrown":
                d = m["params"]["exceptionDetails"]; out.append("exception: " + (d.get("exception", {}).get("description") or d.get("text", ""))[:300] + " @ %s:%s" % (d.get("url", ""), d.get("lineNumber")))
            elif m.get("method") == "Runtime.consoleAPICalled" and m["params"].get("type") == "error":
                out.append("console.error: " + " ".join(str(a.get("value", a.get("description", ""))) for a in m["params"].get("args", []))[:300])
            elif (m.get("method") == "Log.entryAdded" and m["params"]["entry"].get("level") == "error"
                  and not m["params"]["entry"].get("url", "").endswith("/favicon.ico")):   # pedido do proprio navegador
                e = m["params"]["entry"]; out.append("log: %s %s" % (e.get("text", ""), e.get("url", ""))[:300])
        return out

    def wait_for(self, expr, seconds, step=0.25):
        end = time.time() + seconds; v = None
        while time.time() < end:
            v = self.js(expr)
            if v: return v
            time.sleep(step)
            self.drain()
        return v

    def drain(self):
        """recolhe os eventos que chegaram sem pedido (console, excecoes)"""
        previous = self.ws.s.gettimeout()
        self.ws.s.settimeout(0.05)
        try:
            while True: self.events_list.append(json.loads(self.ws.receive()))
        except (socket.timeout, BlockingIOError):
            pass
        finally:
            self.ws.s.settimeout(previous)


def free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p

# Estado do <video> dentro do player, numa linha: o que o teste confere a cada passo.
STATE = ("(() => { const p = document.querySelector('video-player'); const v = p && p.shadowRoot && p.shadowRoot.querySelector('video');"
          " return v ? {t: v.currentTime, w: v.videoWidth, h: v.videoHeight, paused: v.paused, ready: v.readyState, error: v.error ? v.error.code : 0} : null; })()")

def login_in_copy(cdp):
    if not cdp.wait_for("document.querySelector('login-box')?.UserText ? true : false", 10):
        raise Failure("example login did not mount")
    return cdp.js("(async () => { const m = await import('./components/param/GlobalData.js'); m.SetWebApiBaseAddress(location.origin);"
                  " const l = document.querySelector('login-box'); await l.authorize('admin', 'admin', false);"
                  " return l.shadowRoot.getElementById('modalOverlay').style.display === 'none'; })()")


def plays(cdp, scoreboard, label, button, session=None):
    selector = '#library-list .library-item' + ('[data-session-id="%s"]' % session if session else '') + ' .library-actions button'
    clicked = cdp.js("(() => { const p = document.querySelector('video-player'); const bs = [...p.shadowRoot.querySelectorAll(%s)];"
                    " const b = bs.find(x => x.textContent === %s); if (!b) return false; b.click(); return true; })()" % (json.dumps(selector), json.dumps(button)))
    if not scoreboard.check(label + ": button '%s' in the library" % button, clicked): return
    cdp.js("(() => { const v = document.querySelector('video-player').shadowRoot.querySelector('video'); v.muted = true; v.play().catch(() => {}); return 1; })()")
    advanced = cdp.wait_for("(() => { const s = %s; return s && s.t > 1.0 && s.w > 0 ? s : null; })()" % STATE, 25)
    st = cdp.js(STATE)
    scoreboard.check(label + ": the video plays (passes 1 s, with picture)", bool(advanced), st)
    if not advanced: return
    # pausa pelo botao do player, como o usuario (on_play alterna)
    cdp.js("document.querySelector('video-player').shadowRoot.getElementById('play').click(), 1")
    t1 = cdp.js(STATE)["t"]; time.sleep(0.8); t2 = cdp.js(STATE)
    scoreboard.check(label + ": the button pauses the video", t2["paused"] and abs(t2["t"] - t1) < 0.05, (t1, t2))
    cdp.js("(() => { const v = document.querySelector('video-player').shadowRoot.querySelector('video'); v.currentTime = 0.5; v.play().catch(() => {}); return 1; })()")
    came_back = cdp.wait_for("(() => { const s = %s; return s && !s.paused && s.t >= 0.5 && s.t < 1.4 ? s : null; })()" % STATE, 10)
    scoreboard.check(label + ": the seek returns to 0.5 s and keeps playing", bool(came_back), cdp.js(STATE))


def reopen_saved_output(cdp, srv, scoreboard, session):
    """Nova pagina/leitor, mesmos arquivos: tocar o preparado sem pedir outro job."""
    folder = os.path.join(srv.web, "hls", session)

    def files():
        result_ = []
        for root, _, names in os.walk(folder):
            for name in names:
                if not name.lower().endswith((".m3u8", ".mpd", ".mp4", ".m4s", ".webm", ".ts", ".aac", ".opus")): continue
                path = os.path.join(root, name)
                st = os.stat(path)
                result_.append((os.path.relpath(path, folder), st.st_size, st.st_mtime_ns))
        return sorted(result_)

    before = files()
    cdp.call("Network.enable")
    start = len(cdp.events_list)
    cdp.js("window.__test_reopen_output = true; true")
    cdp.call("Page.reload", ignoreCache=True)
    # Nao avalia JavaScript num contexto que esta sendo destruido pela navegacao.
    end = time.time() + 20
    while time.time() < end:
        cdp.drain()
        if any(e.get("method") == "Page.loadEventFired" for e in cdp.events_list[start:]): break
        time.sleep(0.1)
    ready = cdp.wait_for("typeof window.__test_reopen_output === 'undefined' && document.readyState === 'complete'"
                       " && customElements.get('video-player') && document.querySelector('video-player')?.shadowRoot ? true : false", 20)
    if not scoreboard.check("reopening: the page reloads with a new player", ready): return
    if not scoreboard.check("reopening: login on the same temporary copy", login_in_copy(cdp)): return
    selector = '#library-list .library-item[data-session-id="%s"]' % session
    ready = cdp.wait_for("!!document.querySelector('video-player').shadowRoot.querySelector(%s)" % json.dumps(selector), 15)
    if not scoreboard.check("reopening: the library recovers the saved session", ready): return
    plays(cdp, scoreboard, "HLS reaberto", "HLS", session)
    cdp.drain()
    preparations = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.events_list[start:]
                if e.get("method") == "Network.requestWillBeSent"
                and "/api/video/prepare" in e.get("params", {}).get("request", {}).get("url", "")]
    scoreboard.check("reopening: uses the saved files without new preparation", bool(before) and files() == before and not preparations, preparations[:3])
    logins = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.events_list[start:] if e.get("method") == "Network.requestWillBeSent" and "/api/service/login" in e.get("params", {}).get("request", {}).get("url", "")]
    scoreboard.check("reopening: automatic login uses the page origin and port", bool(logins) and all(u.startswith("http://127.0.0.1:%d/" % srv.port) for u in logins), logins)


def cut_file_warning(cdp, srv, scoreboard, prepbench, workdir):
    """Upload real pelo input do componente; cancelar o aviso nao inicia processamento."""
    source = generate_cut_source(prepbench, os.path.join(os.path.abspath(workdir), "sources", "cortada.mp4"))
    cdp.js("(async () => { const p = document.querySelector('video-player'); await p.on_session_new(); return !!p.session_id(); })()")
    obj_ref = cdp.call("Runtime.evaluate", expression="document.querySelector('video-player').file_input", returnByValue=False)["result"]["objectId"]
    cdp.call("DOM.setFileInputFiles", files=[source], objectId=obj_ref)
    plan = cdp.wait_for("document.querySelector('video-player')._plan?.hidden?.seconds > 0 ? document.querySelector('video-player')._plan : null", 25)
    if not scoreboard.check("cut file: real upload identifies the hidden second", plan and abs(float(plan["hidden"]["seconds"]) - 1.0) < 0.02, plan): return
    scoreboard.check("cut file: plan identifies frames before the cut", int(plan["hidden"].get("frames", 0)) > 0)
    ready = cdp.wait_for("!document.querySelector('video-player').frag_start_btn.disabled", 25)
    if not scoreboard.check("cut file: upload ends before fragmentation", ready): return
    start = len(cdp.events_list)
    cdp.js("document.querySelector('video-player').frag_start_btn.click(), true")
    opened = cdp.wait_for("!document.querySelector('video-player').cut_dialog.hidden", 5)
    if not scoreboard.check("cut file: fragmenting opens the warning before starting", opened): return
    text_ = cdp.js("document.querySelector('video-player').shadowRoot.getElementById('cut-text').textContent")
    scoreboard.check("cut file: warning explains the hidden beginning", "1,000" in text_ and "was cut" in text_, text_)
    cdp.js("document.querySelector('video-player').shadowRoot.getElementById('cut-cancel').click(), true")
    scoreboard.check("cut file: cancel closes the warning", cdp.wait_for("document.querySelector('video-player').cut_dialog.hidden", 5))
    cdp.drain()
    jobs = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.events_list[start:]
            if e.get("method") == "Network.requestWillBeSent"
            and any(s in e.get("params", {}).get("request", {}).get("url", "") for s in ("/api/video/prepare-stream/", "/api/video/prepare-dash/", "/api/video/convert/"))]
    st, _, body = srv.request_("GET", "/api/session/get/" + plan["folder"])
    data = json.loads(body)
    scoreboard.check("cut file: cancel creates no job and publishes no format", not jobs and not data.get("running") and not data.get("formats"), jobs)

def exclusive(cdp, srv, scoreboard, main_, other):
    """Exclui pela UI apenas os videos da copia temporaria; confere tambem a pasta real."""
    root = os.path.realpath(os.path.join(srv.web, "hls"))
    folders = {}
    for sid in (main_, other):
        folder = os.path.realpath(os.path.join(root, sid))
        if folder == root or os.path.commonpath((root, folder)) != root:
            raise Failure("deletion folder outside the temporary library")
        folders[sid] = folder

    def selector(sid):
        return '#library-list .library-item[data-session-id="%s"] .library-delete' % sid

    def clica(sid):
        return cdp.js("(() => { const b = document.querySelector('video-player').shadowRoot.querySelector(%s);"
                      " if (!b) return false; b.click(); return true; })()" % json.dumps(selector(sid)))

    buttons = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot;"
                   " return [...r.querySelectorAll('#library-list .library-item')].map(i => { const b = i.querySelector('.library-delete');"
                   " return !!b && b === i.querySelector('.library-actions').lastElementChild && !!b.getAttribute('aria-label'); }); })()")
    if not scoreboard.check("deletion: each video has an accessible button to the right of the formats", len(buttons or []) == 2 and all(buttons), buttons): return
    scoreboard.check("deletion: both folders have the source and the prepared segments",
                   all(os.path.isfile(os.path.join(d, "source.mp4")) and os.path.isfile(os.path.join(d, "master.m3u8")) for d in folders.values()))

    # Captura da biblioteca para conferir o layout, sem depender de videos do repositorio.
    cdp.js("document.querySelector('video-player').shadowRoot.querySelector('.library').scrollIntoView({block:'center'}), 1")
    crop = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot.querySelector('.library').getBoundingClientRect();"
                     " return {x:r.x + scrollX, y:r.y + scrollY, width:r.width, height:r.height, scale:1}; })()")
    png = cdp.call("Page.captureScreenshot", format="png", clip=crop, captureBeyondViewport=True)
    with open(os.path.join(srv.workdir, "library.png"), "wb") as f: f.write(base64.b64decode(png["data"]))

    # O video principal continua em reproducao enquanto outra linha e removida.
    clica(other)
    armed = cdp.js("(() => { const b = document.querySelector('video-player').shadowRoot.querySelector(%s); return {text:b.textContent,label:b.getAttribute('aria-label')}; })()" % json.dumps(selector(other)))
    scoreboard.check("deletion: first click asks for confirmation and keeps the folder", armed["text"] == "Confirm?" and armed["label"].startswith("Confirm") and os.path.isdir(folders[other]), armed)
    expired = cdp.wait_for("document.querySelector('video-player').shadowRoot.querySelector(%s).textContent === 'Delete'" % json.dumps(selector(other)), 6)
    scoreboard.check("deletion: confirmation expires without erasing the video", expired and os.path.isdir(folders[other]))

    # Erro de servidor: a linha e a pasta ficam; o botao volta a aceitar uma tentativa.
    cdp.js("(() => { window._fetch_before_delete = window.fetch; window.fetch = (url, op) =>"
           " String(url) === %s ? Promise.resolve(new Response(JSON.stringify({ok:false,error:'failure simulated'}), {status:500}))"
           " : window._fetch_before_delete(url, op); return 1; })()" % json.dumps("/api/session/delete/" + other))
    try:
        clica(other); clica(other)
        error = cdp.wait_for("document.querySelector('video-player').session_info.textContent.includes('Failed to delete: failure simulated')", 5)
        enabled = cdp.js("!document.querySelector('video-player').shadowRoot.querySelector(%s).disabled" % json.dumps(selector(other)))
        scoreboard.check("deletion: error keeps the row and the folder and allows retrying", error and enabled and os.path.isdir(folders[other]))
    finally:
        cdp.js("window.fetch = window._fetch_before_delete; delete window._fetch_before_delete; 1")

    # O clipe tem so quatro segundos: retoma perto do inicio APOS esperar a confirmacao
    # expirar, para nao confundir fim natural do video com uma pausa causada pela exclusao.
    cdp.js("(() => { const v = document.querySelector('video-player').video; v.currentTime = 0.5; v.play().catch(() => {}); return 1; })()")
    resumed = cdp.wait_for("(() => { const v = document.querySelector('video-player').video; return !v.paused && v.currentTime > 0.6 && v.currentTime < 1.8; })()", 10)
    scoreboard.check("deletion: main video is playing before deleting another row", resumed)
    origin = cdp.js("document.querySelector('video-player').video.getAttribute('src')")
    clica(other); clica(other)
    vanished = cdp.wait_for("!document.querySelector('video-player').shadowRoot.querySelector(%s)" % json.dumps(selector(other)), 10)
    scoreboard.check("deletion: button removes the other video and the whole fragmented folder", vanished and not os.path.exists(folders[other]))
    current = cdp.js("(() => { const p = document.querySelector('video-player'); return {id:p.session_id(), playing:p._library_playing,"
                   " paused:p.video.paused, src:p.video.getAttribute('src')}; })()")
    scoreboard.check("deletion: other video and the current playback are preserved", os.path.isdir(folders[main_]) and current["id"] == main_
                   and current["playing"] == main_ and not current["paused"] and current["src"] == origin, current)

    clica(main_); clica(main_)
    empty = cdp.wait_for("(() => { const p = document.querySelector('video-player'); return !p.shadowRoot.querySelector('#library-list .library-item')"
                       " && !p.library_empty.hidden && !p._session_deleting; })()", 10)
    scoreboard.check("deletion: last video leaves the library and the whole folder is erased", empty and not os.path.exists(folders[main_]))
    released = cdp.js("(() => { const p = document.querySelector('video-player'); return p.video.paused && !p.video.getAttribute('src')"
                     " && !p.hls && !p._dash && !p._source && !p._wants_play && !p.session_id() && p.session_delete_btn.disabled; })()")
    scoreboard.check("deletion: playing video is released and the selection is empty", released)
    st, _, body = srv.get("/api/session/list")
    scoreboard.check("deletion: no deleted session remains on the server", st == 200 and json.loads(body).get("sessions") == [])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=default_bin())
    ap.add_argument("--prepbench", default=None)
    ap.add_argument("--workdir", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "workdir-screen"))
    ap.add_argument("--port", type=int, default=1312)
    ap.add_argument("--browser", default=None)
    ap.add_argument("--page", default=None, help="page folder (default: test/appservertester/web)")
    a = ap.parse_args()
    nav = a.browser or next((n for n in BROWSERS if os.path.exists(n)), None)
    if not nav:
        print("screen: no browser (Edge or Chrome) found; test did not run"); return 77
    scoreboard = Scoreboard(); proc = None; cdp = None
    profile = os.path.join(os.path.abspath(a.workdir), "profile-browser")
    try:
        source = generate_source(a.prepbench or default_prepbench(a.bin), os.path.join(os.path.abspath(a.workdir), "sources", "fonte_640x360_4s.mp4"), 640, 360, 4.0)
        with Server(a.bin, a.workdir, a.port, a.page) as srv:
            # um video pronto na biblioteca, pelas rotas, em HLS, DASH e DASH VP9
            st, _, body = srv.post_json("/api/session/create", {"name": "screen"})
            sid = json.loads(body)["id"]
            st, _, body = srv.request_("POST", "/api/video/prepare", open(source, "rb").read(),
                                      {"X-Hls-Folder": sid, "X-File-Name": "screen.mp4", "Content-Type": "application/octet-stream"}, elapsed=300)
            folder = json.loads(body)["folder"]
            for r in ("/api/video/prepare-stream/" + folder, "/api/video/prepare-dash/%s/vp9" % folder):
                st, ev = srv.sse(r)
                if not ev or ev[-1].get("type") != "done": raise Failure("preparation through the routes failed: %s" % ev[-1:])

            # Outro video, com identidade propria: excluir uma linha nao pode atingir a outra.
            source2 = generate_source(a.prepbench or default_prepbench(a.bin), os.path.join(os.path.abspath(a.workdir), "sources", "fonte_320x180_2s.mp4"), 320, 180, 2.0)
            st, _, body = srv.post_json("/api/session/create", {"name": "another video"})
            sid2 = json.loads(body)["id"]
            st, _, body = srv.request_("POST", "/api/video/prepare", open(source2, "rb").read(),
                                      {"X-Hls-Folder": sid2, "X-File-Name": "outro-video-preparado.mp4", "Content-Type": "application/octet-stream"}, elapsed=300)
            folder2 = json.loads(body)["folder"]
            st, ev = srv.sse("/api/video/prepare-stream/" + folder2)
            if not ev or ev[-1].get("type") != "done": raise Failure("preparation of the second video failed: %s" % ev[-1:])

            if os.path.exists(profile): shutil.rmtree(profile, ignore_errors=True)
            pd = free_port()
            proc = subprocess.Popen([nav, "--headless=new", "--remote-debugging-port=%d" % pd, "--user-data-dir=" + profile,
                                     "--no-first-run", "--no-default-browser-check", "--autoplay-policy=no-user-gesture-required",
                                     "--disable-extensions", "--mute-audio", "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            target = None; end = time.time() + 20
            while time.time() < end and not target:
                try:
                    c = http.client.HTTPConnection("127.0.0.1", pd, timeout=2); c.request("GET", "/json/list")
                    target = next((t for t in json.loads(c.getresponse().read()) if t.get("type") == "page"), None); c.close()
                except (OSError, ValueError):
                    time.sleep(0.3)
            if not target: raise Failure("the browser did not open the debugging port")
            cdp = CDP(WS(target["webSocketDebuggerUrl"]))
            cdp.call("Runtime.enable"); cdp.call("Log.enable"); cdp.call("Page.enable")
            cdp.call("Emulation.setDeviceMetricsOverride", width=1440, height=1000, deviceScaleFactor=1, mobile=False)
            cdp.call("Page.navigate", url="http://127.0.0.1:%d/index.html" % a.port)

            print("-- page")
            ready = cdp.wait_for("customElements.get('video-player') && document.querySelector('video-player').shadowRoot ? true : false", 20)
            scoreboard.check("the video-player component mounts", ready)
            # O teste autentica SO na copia temporaria; o exemplo usa a origem da pagina.
            scoreboard.check("example login closed on the temporary copy", login_in_copy(cdp))
            n = cdp.js("(() => { const P = customElements.get('video-player').prototype; return Object.getOwnPropertyNames(P).length; })()")
            scoreboard.check("the player has the methods of all modules (>= 120 names)", (n or 0) >= 120, n)
            # os elementos que o nucleo do player procura por id: a lista vem do proprio video-player.js
            ids = sorted(set(re.findall(r"shadowRoot\.querySelector\('#([A-Za-z0-9_-]+)'\)", open(os.path.join(ROOT, "test", "appservertester", "web",
                         "components", "ui", "player", "video-player.js"), encoding="utf-8").read())))
            remaining = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot; return %s.filter(i => !r.getElementById(i)); })()" % json.dumps(ids))
            scoreboard.check("the assembly has the %d elements the core looks for" % len(ids), len(ids) > 50 and remaining == [], remaining)
            items = cdp.wait_for("document.querySelector('video-player').shadowRoot.querySelectorAll('#library-list .library-item').length", 15)
            scoreboard.check("the library shows the prepared video", (items or 0) >= 1, items)
            buttons = cdp.js("[...document.querySelector('video-player').shadowRoot.querySelectorAll('#library-list .library-item .library-actions button')].map(b => b.textContent)")
            scoreboard.check("the video has the HLS, DASH and DASH VP9 buttons", all(b in (buttons or []) for b in ("HLS", "DASH", "DASH VP9")), buttons)

            print("-- reopening the saved output")
            reopen_saved_output(cdp, srv, scoreboard, folder)
            for rot, button in (("HLS", "HLS"), ("DASH (H.264)", "DASH"), ("DASH VP9", "DASH VP9")):
                print("-- " + rot)
                plays(cdp, scoreboard, rot, button)
            print("-- deletion through the library")
            exclusive(cdp, srv, scoreboard, folder, folder2)
            print("-- cut file warning")
            cut_file_warning(cdp, srv, scoreboard, a.prepbench or default_prepbench(a.bin), a.workdir)
            cdp.drain()
            errors_list = cdp.errors_list()
            scoreboard.check("no console error nor page exception", not errors_list, errors_list[:5])
            scoreboard.check("server still standing", srv.live_())
    except (Failure, OSError, ValueError) as e:
        scoreboard.check("test environment", False, e)
    finally:
        close_browser(proc, cdp)
    return scoreboard.summary("screen")


def close_browser(proc, cdp):
    """Fecha o navegador inteiro. So o terminate() do processo lancado nao basta: no Windows os
    processos filhos do Edge ficavam vivos, segurando o perfil, e o proximo teste nao abria."""
    if not proc: return
    if cdp:
        try: cdp.call("Browser.close")
        except (Failure, OSError): pass
    try:
        proc.wait(10)
    except subprocess.TimeoutExpired:
        if os.name == "nt": subprocess.run(["taskkill", "/T", "/F", "/PID", str(proc.pid)], capture_output=True)
        else: proc.kill()
        proc.wait(10)

if __name__ == "__main__":
    sys.exit(main())
