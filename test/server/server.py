#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Base comum dos testes de servidor inteiro (RELEASE.html, item 2.4.3): sobe uma COPIA do servidor
#  de teste numa pasta de trabalho propria (binarios, appservertester.json, pasta web), gera as
#  fontes de video com o prepbench --generate e fala HTTP e SSE com ele. So biblioteca padrao do
#  Python: roda igual no Windows e no Linux, sem curl.
#
#  A biblioteca de videos do repositorio (test/appservertester/web/hls) nunca e tocada: a pasta web
#  da copia e outra, com links para o conteudo estatico da pagina.

import http.client, json, os, shutil, subprocess, sys, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
WINDOWS = os.name == "nt"
EXE = "appservertester.exe" if WINDOWS else "appservertester"

# O que o servidor precisa ao lado do executavel para subir com todos os codecs.
def _binaries(folder):
    if WINDOWS:
        names = [EXE, "Xplatbase.dll", "libde265.dll", "openh264.dll"]
        names += [f for f in os.listdir(folder) if f.startswith("codec_") and f.endswith("_plugin.dll")]
    else:
        names = [EXE] + [f for f in os.listdir(folder) if f.startswith("lib") and ".so" in f and not f.startswith("libmod_")]
    return names

def default_bin():
    return os.path.join(ROOT, "x64", "Release") if WINDOWS else os.path.join(os.path.expanduser("~"), "build", "appserver-fase4")

def default_prepbench(bin_dir):
    return os.path.join(bin_dir, "prepbench.exe" if WINDOWS else "prepbench")


class Failure(Exception):
    pass


class Server:
    """Copia do servidor de teste numa pasta de trabalho. Use com 'with'."""

    def __init__(self, bin_dir, workdir, port, page=None):
        self.bin_dir, self.workdir, self.port = bin_dir, os.path.abspath(workdir), port
        self.page = page or os.path.join(ROOT, "test", "appservertester", "web")   # outra versao da pagina, se quiser
        self.bin = os.path.join(self.workdir, "bin")
        self.web = os.path.join(self.workdir, "web")
        self.proc = None

    def __enter__(self):
        for p in (self.bin, self.web):
            if os.path.exists(p): shutil.rmtree(p)
        os.makedirs(self.bin); os.makedirs(os.path.join(self.web, "hls"))
        for n in _binaries(self.bin_dir):
            shutil.copy2(os.path.join(self.bin_dir, n), self.bin)
        # a pagina (para o teste de tela): copia rasa do que e estatico, sem a biblioteca de videos
        page = self.page
        for n in os.listdir(page):
            if n == "hls": continue
            o = os.path.join(page, n)
            (shutil.copytree if os.path.isdir(o) else shutil.copy2)(o, os.path.join(self.web, n))
        with open(os.path.join(self.bin, "appservertester.json"), "w", encoding="utf-8") as f:
            json.dump({"web": self.web.replace("\\", "/"), "port": self.port}, f)
        self.log = open(os.path.join(self.workdir, "server.log"), "wb")
        self.proc = subprocess.Popen([os.path.join(self.bin, EXE)], cwd=self.bin, stdout=self.log, stderr=subprocess.STDOUT)
        end = time.time() + 30
        while time.time() < end:
            if self.proc.poll() is not None:
                raise Failure("the server exited while starting (code %s); see %s" % (self.proc.returncode, self.log.name))
            try:
                if self.get("/api/session/list")[0] == 200: return self
            except OSError:
                pass
            time.sleep(0.3)
        raise Failure("the server did not answer in 30 s")

    def __exit__(self, *a):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try: self.proc.wait(10)
            except subprocess.TimeoutExpired: self.proc.kill()
        if getattr(self, "log", None): self.log.close()

    def live_(self):
        return self.proc is not None and self.proc.poll() is None

    # ---- HTTP -------------------------------------------------------------------------------
    def request_(self, method, path, body=None, hdr=None, elapsed=60):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=elapsed)
        try:
            c.request(method, path, body=body, headers=hdr or {})
            r = c.getresponse()
            return r.status, {k.lower(): v for k, v in r.getheaders()}, r.read()
        finally:
            c.close()

    def get(self, path, hdr=None, elapsed=60):
        return self.request_("GET", path, None, hdr, elapsed)

    def post_json(self, path, obj):
        return self.request_("POST", path, json.dumps(obj).encode("utf-8"), {"Content-Type": "application/json"})

    def sse(self, path, elapsed=900):
        """Le um fluxo SSE ate o servidor fechar; devolve a lista de eventos (dict) e o status."""
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=elapsed)
        ev = []
        try:
            c.request("GET", path, headers={"Accept": "text/event-stream"})
            r = c.getresponse()
            for line in r:
                line = line.decode("utf-8", "replace").rstrip("\r\n")
                if line.startswith("data:"):
                    try: ev.append(json.loads(line[5:].strip()))
                    except ValueError: ev.append({"type": "JSON-INVALIDO", "text": line[5:]})
            return r.status, ev
        finally:
            c.close()


def generate_source(prepbench, output, width, height, seconds):
    if os.path.exists(output): return output
    os.makedirs(os.path.dirname(output), exist_ok=True)
    r = subprocess.run([prepbench, "--generate", output, str(width), str(height), str(seconds)], capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(output):
        raise Failure("prepbench --generate failed (%d): %s %s" % (r.returncode, r.stdout[-400:], r.stderr[-400:]))
    return output


class Scoreboard:
    """Lista de verificacoes: cada uma passa ou falha com o motivo."""

    def __init__(self):
        self.items = []

    def check(self, name, ok, detail=""):
        self.items.append((name, bool(ok), detail))
        print(("  ok    " if ok else "  FAIL  ") + name + ("" if ok or not detail else "  -- " + str(detail)[:300]))
        sys.stdout.flush()
        return bool(ok)

    def summary(self, title):
        failures = [i for i in self.items if not i[1]]
        print("%s: %d checks, %d failed" % (title, len(self.items), len(failures)))
        return 0 if not failures else 1
