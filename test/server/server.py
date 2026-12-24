#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Base comum dos testes de servidor inteiro (RELEASE.html, item 2.4.3): sobe uma COPIA do servidor
#  de teste numa pasta de trabalho propria (binarios, appservertester.json, pasta web), gera as
#  fontes de video com o prepbench --gera e fala HTTP e SSE com ele. So biblioteca padrao do
#  Python: roda igual no Windows e no Linux, sem curl.
#
#  A biblioteca de videos do repositorio (test/appservertester/web/hls) nunca e tocada: a pasta web
#  da copia e outra, com links para o conteudo estatico da pagina.

import http.client, json, os, shutil, subprocess, sys, time

RAIZ = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
WINDOWS = os.name == "nt"
EXE = "appservertester.exe" if WINDOWS else "appservertester"

# O que o servidor precisa ao lado do executavel para subir com todos os codecs.
def _binarios(pasta):
    if WINDOWS:
        nomes = [EXE, "Xplatbase.dll", "libde265.dll", "openh264.dll"]
        nomes += [f for f in os.listdir(pasta) if f.startswith("codec_") and f.endswith("_plugin.dll")]
    else:
        nomes = [EXE] + [f for f in os.listdir(pasta) if f.startswith("lib") and ".so" in f and not f.startswith("libmod_")]
    return nomes

def bin_padrao():
    return os.path.join(RAIZ, "x64", "Release") if WINDOWS else os.path.join(os.path.expanduser("~"), "build", "appserver-fase4")

def prepbench_padrao(bin_dir):
    return os.path.join(bin_dir, "prepbench.exe" if WINDOWS else "prepbench")


class Falha(Exception):
    pass


class Servidor:
    """Copia do servidor de teste numa pasta de trabalho. Use com 'with'."""

    def __init__(self, bin_dir, trabalho, porta, pagina=None):
        self.bin_dir, self.trabalho, self.porta = bin_dir, os.path.abspath(trabalho), porta
        self.pagina = pagina or os.path.join(RAIZ, "test", "appservertester", "web")   # outra versao da pagina, se quiser
        self.bin = os.path.join(self.trabalho, "bin")
        self.web = os.path.join(self.trabalho, "web")
        self.proc = None

    def __enter__(self):
        for p in (self.bin, self.web):
            if os.path.exists(p): shutil.rmtree(p)
        os.makedirs(self.bin); os.makedirs(os.path.join(self.web, "hls"))
        for n in _binarios(self.bin_dir):
            shutil.copy2(os.path.join(self.bin_dir, n), self.bin)
        # a pagina (para o teste de tela): copia rasa do que e estatico, sem a biblioteca de videos
        pagina = self.pagina
        for n in os.listdir(pagina):
            if n == "hls": continue
            o = os.path.join(pagina, n)
            (shutil.copytree if os.path.isdir(o) else shutil.copy2)(o, os.path.join(self.web, n))
        with open(os.path.join(self.bin, "appservertester.json"), "w", encoding="utf-8") as f:
            json.dump({"web": self.web.replace("\\", "/"), "port": self.porta}, f)
        self.log = open(os.path.join(self.trabalho, "servidor.log"), "wb")
        self.proc = subprocess.Popen([os.path.join(self.bin, EXE)], cwd=self.bin, stdout=self.log, stderr=subprocess.STDOUT)
        fim = time.time() + 30
        while time.time() < fim:
            if self.proc.poll() is not None:
                raise Falha("o servidor saiu ao subir (codigo %s); ver %s" % (self.proc.returncode, self.log.name))
            try:
                if self.get("/api/session/list")[0] == 200: return self
            except OSError:
                pass
            time.sleep(0.3)
        raise Falha("o servidor nao respondeu em 30 s")

    def __exit__(self, *a):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try: self.proc.wait(10)
            except subprocess.TimeoutExpired: self.proc.kill()
        if getattr(self, "log", None): self.log.close()

    def vivo(self):
        return self.proc is not None and self.proc.poll() is None

    # ---- HTTP -------------------------------------------------------------------------------
    def pedido(self, metodo, caminho, corpo=None, cab=None, tempo=60):
        c = http.client.HTTPConnection("127.0.0.1", self.porta, timeout=tempo)
        try:
            c.request(metodo, caminho, body=corpo, headers=cab or {})
            r = c.getresponse()
            return r.status, {k.lower(): v for k, v in r.getheaders()}, r.read()
        finally:
            c.close()

    def get(self, caminho, cab=None, tempo=60):
        return self.pedido("GET", caminho, None, cab, tempo)

    def post_json(self, caminho, obj):
        return self.pedido("POST", caminho, json.dumps(obj).encode("utf-8"), {"Content-Type": "application/json"})

    def sse(self, caminho, tempo=900):
        """Le um fluxo SSE ate o servidor fechar; devolve a lista de eventos (dict) e o status."""
        c = http.client.HTTPConnection("127.0.0.1", self.porta, timeout=tempo)
        ev = []
        try:
            c.request("GET", caminho, headers={"Accept": "text/event-stream"})
            r = c.getresponse()
            for linha in r:
                linha = linha.decode("utf-8", "replace").rstrip("\r\n")
                if linha.startswith("data:"):
                    try: ev.append(json.loads(linha[5:].strip()))
                    except ValueError: ev.append({"type": "JSON-INVALIDO", "texto": linha[5:]})
            return r.status, ev
        finally:
            c.close()


def gera_fonte(prepbench, saida, largura, altura, segundos):
    if os.path.exists(saida): return saida
    os.makedirs(os.path.dirname(saida), exist_ok=True)
    r = subprocess.run([prepbench, "--gera", saida, str(largura), str(altura), str(segundos)], capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(saida):
        raise Falha("prepbench --gera falhou (%d): %s %s" % (r.returncode, r.stdout[-400:], r.stderr[-400:]))
    return saida


class Placar:
    """Lista de verificacoes: cada uma passa ou falha com o motivo."""

    def __init__(self):
        self.itens = []

    def confere(self, nome, ok, detalhe=""):
        self.itens.append((nome, bool(ok), detalhe))
        print(("  ok    " if ok else "  FALHA ") + nome + ("" if ok or not detalhe else "  -- " + str(detalhe)[:300]))
        sys.stdout.flush()
        return bool(ok)

    def resumo(self, titulo):
        falhas = [i for i in self.itens if not i[1]]
        print("%s: %d verificacoes, %d falharam" % (titulo, len(self.itens), len(falhas)))
        return 0 if not falhas else 1
