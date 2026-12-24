#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Condutor do navegador para os testes do WebRtc (etapa 0.6): abre Chrome (ou Chromium,
#  Edge) sem janela, comandado pelo protocolo de depuracao (CDP), reaproveitando o cliente
#  WebSocket/CDP de test/server/screen.py -- nada para instalar.
#
#  Qual navegador: --browser <exe>, ou a variavel WEBRTC_BROWSER, ou o primeiro que existir
#  na lista abaixo (Chrome primeiro, por decisao do dono do projeto; Chromium e Edge servem).
#  Sem navegador, quem chama recebe None e deve sair com 77 (pulado).
#
#  Camera e microfone falsos (testes de envio): passar camera_y4m / microfone_wav.

import http.client, json, os, shutil, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "test", "server"))
from screen import WS, CDP, Failure   # noqa: E402  (cliente CDP do repositorio)

CANDIDATES = [
    r"C:\Program Files\Google\Chrome\Application\chrome.exe",
    r"C:\Program Files (x86)\Google\Chrome\Application\chrome.exe",
    "/usr/bin/google-chrome", "/usr/bin/chromium", "/usr/bin/chromium-browser",
    r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe", "/usr/bin/microsoft-edge",
]


def find_browser(explicit=None):
    if os.environ.get("WEBRTC_NO_BROWSER") == "1":   # simula a maquina sem navegador (4.9)
        return None
    for c in ([explicit] if explicit else []) + ([os.environ["WEBRTC_BROWSER"]] if os.environ.get("WEBRTC_BROWSER") else []) + CANDIDATES:
        if c and os.path.exists(c):
            return c
    return None


def _free_port():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p


class Browser:
    """with Navegador() as nav: nav.cdp.js("...")"""

    def __init__(self, exe=None, camera_y4m=None, microphone_wav=None, extras=None, url="about:blank"):
        self.exe = find_browser(exe)
        self.proc = None; self.cdp = None
        self.profile = tempfile.mkdtemp(prefix="webrtc-nav-")
        self.args = ["--headless=new", "--no-first-run", "--no-default-browser-check", "--disable-extensions",
                     "--autoplay-policy=no-user-gesture-required", "--mute-audio",
                     # sem pedir permissao de camera/microfone; dispositivos falsos se pedidos
                     "--use-fake-ui-for-media-stream"]
        if camera_y4m or microphone_wav:
            self.args.append("--use-fake-device-for-media-stream")
        if camera_y4m:
            self.args.append("--use-file-for-fake-video-capture=" + camera_y4m)
        if microphone_wav:
            self.args.append("--use-file-for-fake-audio-capture=" + microphone_wav)
        self.args += extras or []
        # a server reached by a non-local http address (e.g. the WSL machine): Chrome only gives the camera and
        # the microphone to secure origins, so that address is treated as one
        base = os.environ.get("PRACTICAL_BASE", "")
        if base.startswith("http://") and not base.startswith(("http://127.0.0.1", "http://localhost")):
            self.args.append("--unsafely-treat-insecure-origin-as-secure=" + base)
        self.url = url

    def __enter__(self):
        if not self.exe:
            return self
        pd = _free_port()
        self.proc = subprocess.Popen([self.exe, "--remote-debugging-port=%d" % pd, "--user-data-dir=" + self.profile] + self.args + [self.url],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        target = None; end = time.time() + 20
        while time.time() < end and not target:
            try:
                c = http.client.HTTPConnection("127.0.0.1", pd, timeout=2); c.request("GET", "/json/list")
                target = next((t for t in json.loads(c.getresponse().read()) if t.get("type") == "page"), None); c.close()
            except (OSError, ValueError):
                time.sleep(0.3)
        if not target:
            self.__exit__(None, None, None)
            raise Failure("the browser did not open the debugging port")
        self.cdp = CDP(WS(target["webSocketDebuggerUrl"], elapsed=60))
        self.cdp.call("Runtime.enable")
        # espera a pagina pedida terminar de carregar: o primeiro alvo pode ainda ser about:blank,
        # e um comando antes disso nao acha as funcoes da pagina
        if self.url.startswith("http"):
            end = time.time() + 20
            while time.time() < end:
                try:
                    if self.cdp.js(f"document.readyState === 'complete' && location.href.startsWith({json.dumps(self.url)})"):
                        break
                except Failure:
                    pass
                time.sleep(0.1)
        return self

    def version(self):
        return self.cdp.js("navigator.userAgent") if self.cdp else None

    def __exit__(self, *a):
        if self.proc:
            if self.cdp:
                try: self.cdp.call("Browser.close")
                except (Failure, OSError): pass
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                if os.name == "nt": subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.proc.pid)], capture_output=True)
                else: self.proc.kill()
                self.proc.wait(10)
        shutil.rmtree(self.profile, ignore_errors=True)
        return False


# ---- auto-teste (pendencia 4.9, A4): "o Chrome abre, executa JavaScript e fecha; sem navegador sai 77" ----
# Caso Tools.BrowserOpensRunsCloses. Abre sem janela, executa JavaScript (uma conta, e o
# leitor de barras da pagina de interop -- o mesmo algoritmo de interop/index.html -- sobre 64
# quadros desenhados num canvas), fecha, e confere que o processo acabou e a pasta de perfil sumiu.

JS_BARS = r"""
(() => {
  const screen = document.createElement('canvas'); screen.width = 320; screen.height = 180;
  const ctx = screen.getContext('2d', {willReadFrequently: true});
  let correct = 0;
  for (let n = 0; n < 64 * 64; n += 63) {
    ctx.fillStyle = 'rgb(32,32,32)'; ctx.fillRect(0, 0, 320, 180);
    for (let bit = 0; bit < 12; bit++) {
      ctx.fillStyle = (n >> bit) & 1 ? 'rgb(255,255,255)' : 'rgb(0,0,0)';
      ctx.fillRect(16 + bit * 24, 35, 18, 110);
    }
    const barras = ctx.getImageData(0, 90, 320, 1).data;   // o leitor de interop/index.html
    let number = 0;
    for (let bit = 0; bit < 12; bit++) {
      const at = (25 + bit * 24) * 4;
      if ((barras[at] + barras[at + 1] + barras[at + 2]) / 3 > 128) number |= 1 << bit;
    }
    if (number === n) correct++;
  }
  return correct;
})()
"""


def check():
    exe = find_browser()
    if not exe:
        print("browser: no Chrome/Chromium/Edge found: skipped (77)", flush=True)
        return 77
    print("browser: opening %s" % exe, flush=True)
    t0 = time.time()
    with Browser(exe) as nav:
        if not nav.cdp:
            print("browser: did not open", flush=True); return 1
        version = nav.version()
        conta = nav.cdp.js("6 * 7")
        right = nav.cdp.js(JS_BARS)
        proc, profile = nav.proc, nav.profile
    did_close = proc.poll() is not None
    print("browser: %s; 6*7 = %s; bars read right %s of 66; closed %s, profile erased %s (%.1f s)"
          % ((version or "?")[:60], conta, right, did_close, not os.path.exists(profile), time.time() - t0), flush=True)
    return 0 if conta == 42 and right == 66 and did_close and not os.path.exists(profile) else 1


if __name__ == "__main__":
    if "--check" in sys.argv:
        sys.exit(check())
