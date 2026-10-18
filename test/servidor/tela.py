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
#  uso: python tela.py [--bin <pasta>] [--trabalho <pasta>] [--porta N] [--navegador <exe>]

import argparse, base64, json, os, re, shutil, socket, struct, subprocess, sys, time, http.client
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from servidor import Servidor, Placar, Falha, gera_fonte, bin_padrao, prepbench_padrao, RAIZ
from fonte_cortada import gera_fonte_cortada

NAVEGADORES = [r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe", r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
               r"C:\Program Files\Google\Chrome\Application\chrome.exe", "/usr/bin/chromium", "/usr/bin/chromium-browser",
               "/usr/bin/google-chrome", "/usr/bin/microsoft-edge"]

# ---- WebSocket minimo (RFC 6455): o que o CDP precisa -- texto, mascara do cliente, 64 bits ----
class WS:
    def __init__(self, url, tempo=30):
        hp, caminho = url[len("ws://"):].split("/", 1)
        host, porta = hp.split(":")
        self.s = socket.create_connection((host, int(porta)), timeout=tempo)
        chave = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET /%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (caminho, hp, chave)).encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            b = self.s.recv(4096)
            if not b: raise Falha("WebSocket: conexao fechada no aperto de mao")
            resp += b
        if b" 101 " not in resp.split(b"\r\n")[0]: raise Falha("WebSocket recusado: %r" % resp[:200])
        self.buf = resp.split(b"\r\n\r\n", 1)[1]
        self.partes, self.opcode = [], 0

    def _envia_quadro(self, opcode, dados):
        n = len(dados)
        cab = bytes([0x80 | opcode]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536
                                       else bytes([0x80 | 127]) + struct.pack(">Q", n))
        mascara = os.urandom(4)
        self.s.sendall(cab + mascara + bytes(b ^ mascara[i % 4] for i, b in enumerate(dados)))

    def envia(self, texto):
        self._envia_quadro(1, texto.encode("utf-8"))

    def _garante(self, n):
        # Timeout nao consome bytes. drena() usa 50ms: o quadro pode estar pela metade.
        while len(self.buf) < n:
            b = self.s.recv(65536)
            if not b: raise Falha("WebSocket: conexao fechada")
            self.buf += b

    def _quadro(self):
        self._garante(2)
        b0, b1 = self.buf[:2]
        if b0 & 0x70 or b1 & 0x80: raise Falha("WebSocket: quadro do navegador invalido")
        n, pos = b1 & 0x7f, 2
        if n == 126:
            self._garante(4); n, pos = struct.unpack(">H", self.buf[2:4])[0], 4
        elif n == 127:
            self._garante(10); n, pos = struct.unpack(">Q", self.buf[2:10])[0], 10
        if (b0 & 0x0f) >= 8 and (not b0 & 0x80 or n > 125):
            raise Falha("WebSocket: quadro de controle invalido")
        self._garante(pos + n)
        dados, self.buf = self.buf[pos:pos + n], self.buf[pos + n:]
        return b0, dados

    def recebe(self):
        while True:
            b0, dados = self._quadro()
            op = b0 & 0x0f
            if op == 8: raise Falha("WebSocket: o navegador fechou")
            if op == 9:
                self._envia_quadro(10, dados)
                continue
            if op == 10: continue
            if op == 1:
                if self.opcode: raise Falha("WebSocket: mensagem interrompeu uma fragmentada")
                self.opcode = op
            elif op != 0 or not self.opcode:
                raise Falha("WebSocket: continuacao ou opcode invalido")
            self.partes.append(dados)
            if b0 & 0x80:
                texto = b"".join(self.partes).decode("utf-8", "replace")
                self.partes, self.opcode = [], 0
                return texto


class CDP:
    def __init__(self, ws):
        self.ws, self.n, self.eventos = ws, 0, []

    def chama(self, metodo, **params):
        self.n += 1; meu = self.n
        if os.environ.get("CDP_TRACE"): print("CDP >", meu, metodo, flush=True)
        self.ws.envia(json.dumps({"id": meu, "method": metodo, "params": params}))
        while True:
            try:
                m = json.loads(self.ws.recebe())
            except socket.timeout as e:
                raise Falha("CDP: timeout aguardando %s (ultimos eventos: %s)" % (metodo, [x.get("method", x.get("id")) for x in self.eventos[-4:]])) from e
            if m.get("id") == meu:
                if "error" in m: raise Falha("%s: %s" % (metodo, m["error"]))
                if os.environ.get("CDP_TRACE"): print("CDP <", meu, metodo, flush=True)
                return m.get("result", {})
            self.eventos.append(m)
            if m.get("method") == "Page.javascriptDialogOpening":
                self.n += 1
                self.ws.envia(json.dumps({"id": self.n, "method": "Page.handleJavaScriptDialog", "params": {"accept": False}}))
                raise Falha("dialogo inesperado: " + m.get("params", {}).get("message", ""))

    def js(self, expr, espera=True):
        r = self.chama("Runtime.evaluate", expression=expr, awaitPromise=espera, returnByValue=True)
        if "exceptionDetails" in r: raise Falha("JS: %s" % json.dumps(r["exceptionDetails"])[:400])
        return r.get("result", {}).get("value")

    def erros(self):
        """erros do console e excecoes da pagina recebidos ate agora"""
        out = []
        for m in self.eventos:
            if m.get("method") == "Runtime.exceptionThrown":
                d = m["params"]["exceptionDetails"]; out.append("excecao: " + (d.get("exception", {}).get("description") or d.get("text", ""))[:300])
            elif m.get("method") == "Runtime.consoleAPICalled" and m["params"].get("type") == "error":
                out.append("console.error: " + " ".join(str(a.get("value", a.get("description", ""))) for a in m["params"].get("args", []))[:300])
            elif (m.get("method") == "Log.entryAdded" and m["params"]["entry"].get("level") == "error"
                  and not m["params"]["entry"].get("url", "").endswith("/favicon.ico")):   # pedido do proprio navegador
                e = m["params"]["entry"]; out.append("log: %s %s" % (e.get("text", ""), e.get("url", ""))[:300])
        return out

    def espera(self, expr, segundos, passo=0.25):
        fim = time.time() + segundos; v = None
        while time.time() < fim:
            v = self.js(expr)
            if v: return v
            time.sleep(passo)
            self.drena()
        return v

    def drena(self):
        """recolhe os eventos que chegaram sem pedido (console, excecoes)"""
        anterior = self.ws.s.gettimeout()
        self.ws.s.settimeout(0.05)
        try:
            while True: self.eventos.append(json.loads(self.ws.recebe()))
        except (socket.timeout, BlockingIOError):
            pass
        finally:
            self.ws.s.settimeout(anterior)


def porta_livre():
    s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; s.close(); return p

# Estado do <video> dentro do player, numa linha: o que o teste confere a cada passo.
ESTADO = ("(() => { const p = document.querySelector('video-player'); const v = p && p.shadowRoot && p.shadowRoot.querySelector('video');"
          " return v ? {t: v.currentTime, w: v.videoWidth, h: v.videoHeight, pausado: v.paused, pronto: v.readyState, erro: v.error ? v.error.code : 0} : null; })()")

def login_na_copia(cdp):
    if not cdp.espera("document.querySelector('login-box')?.UserText ? true : false", 10):
        raise Falha("login do exemplo nao montou")
    return cdp.js("(async () => { const m = await import('./components/param/GlobalData.js'); m.SetWebApiBaseAddress(location.origin);"
                  " const l = document.querySelector('login-box'); await l.authorize('admin', 'admin', false);"
                  " return l.shadowRoot.getElementById('modalOverlay').style.display === 'none'; })()")


def toca(cdp, placar, rotulo, botao, sessao=None):
    seletor = '#library-list .library-item' + ('[data-session-id="%s"]' % sessao if sessao else '') + ' .library-actions button'
    clicou = cdp.js("(() => { const p = document.querySelector('video-player'); const bs = [...p.shadowRoot.querySelectorAll(%s)];"
                    " const b = bs.find(x => x.textContent === %s); if (!b) return false; b.click(); return true; })()" % (json.dumps(seletor), json.dumps(botao)))
    if not placar.confere(rotulo + ": botao '%s' na biblioteca" % botao, clicou): return
    cdp.js("(() => { const v = document.querySelector('video-player').shadowRoot.querySelector('video'); v.muted = true; v.play().catch(() => {}); return 1; })()")
    andou = cdp.espera("(() => { const s = %s; return s && s.t > 1.0 && s.w > 0 ? s : null; })()" % ESTADO, 25)
    st = cdp.js(ESTADO)
    placar.confere(rotulo + ": o video toca (passa de 1 s, com imagem)", bool(andou), st)
    if not andou: return
    # pausa pelo botao do player, como o usuario (on_play alterna)
    cdp.js("document.querySelector('video-player').shadowRoot.getElementById('play').click(), 1")
    t1 = cdp.js(ESTADO)["t"]; time.sleep(0.8); t2 = cdp.js(ESTADO)
    placar.confere(rotulo + ": o botao pausa o video", t2["pausado"] and abs(t2["t"] - t1) < 0.05, (t1, t2))
    cdp.js("(() => { const v = document.querySelector('video-player').shadowRoot.querySelector('video'); v.currentTime = 0.5; v.play().catch(() => {}); return 1; })()")
    voltou = cdp.espera("(() => { const s = %s; return s && !s.pausado && s.t >= 0.5 && s.t < 1.4 ? s : null; })()" % ESTADO, 10)
    placar.confere(rotulo + ": a busca volta para 0,5 s e segue tocando", bool(voltou), cdp.js(ESTADO))


def reabre_saida_salva(cdp, srv, placar, sessao):
    """Nova pagina/leitor, mesmos arquivos: tocar o preparado sem pedir outro job."""
    pasta = os.path.join(srv.web, "hls", sessao)

    def arquivos():
        resultado = []
        for raiz, _, nomes in os.walk(pasta):
            for nome in nomes:
                if not nome.lower().endswith((".m3u8", ".mpd", ".mp4", ".m4s", ".webm", ".ts", ".aac", ".opus")): continue
                caminho = os.path.join(raiz, nome)
                st = os.stat(caminho)
                resultado.append((os.path.relpath(caminho, pasta), st.st_size, st.st_mtime_ns))
        return sorted(resultado)

    antes = arquivos()
    cdp.chama("Network.enable")
    inicio = len(cdp.eventos)
    cdp.js("window.__teste_reabrir_saida = true; true")
    cdp.chama("Page.reload", ignoreCache=True)
    # Nao avalia JavaScript num contexto que esta sendo destruido pela navegacao.
    fim = time.time() + 20
    while time.time() < fim:
        cdp.drena()
        if any(e.get("method") == "Page.loadEventFired" for e in cdp.eventos[inicio:]): break
        time.sleep(0.1)
    pronto = cdp.espera("typeof window.__teste_reabrir_saida === 'undefined' && document.readyState === 'complete'"
                       " && customElements.get('video-player') && document.querySelector('video-player')?.shadowRoot ? true : false", 20)
    if not placar.confere("reabertura: a pagina recarrega com um player novo", pronto): return
    if not placar.confere("reabertura: login na mesma copia temporaria", login_na_copia(cdp)): return
    seletor = '#library-list .library-item[data-session-id="%s"]' % sessao
    pronto = cdp.espera("!!document.querySelector('video-player').shadowRoot.querySelector(%s)" % json.dumps(seletor), 15)
    if not placar.confere("reabertura: a biblioteca recupera a sessao salva", pronto): return
    toca(cdp, placar, "HLS reaberto", "HLS", sessao)
    cdp.drena()
    preparos = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.eventos[inicio:]
                if e.get("method") == "Network.requestWillBeSent"
                and "/api/video/prepare" in e.get("params", {}).get("request", {}).get("url", "")]
    placar.confere("reabertura: usa os arquivos salvos sem novo preparo", bool(antes) and arquivos() == antes and not preparos, preparos[:3])
    logins = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.eventos[inicio:] if e.get("method") == "Network.requestWillBeSent" and "/api/service/login" in e.get("params", {}).get("request", {}).get("url", "")]
    placar.confere("reabertura: login automatico usa a origem e a porta da pagina", bool(logins) and all(u.startswith("http://127.0.0.1:%d/" % srv.porta) for u in logins), logins)


def aviso_arquivo_cortado(cdp, srv, placar, prepbench, trabalho):
    """Upload real pelo input do componente; cancelar o aviso nao inicia processamento."""
    fonte = gera_fonte_cortada(prepbench, os.path.join(os.path.abspath(trabalho), "fontes", "cortada.mp4"))
    cdp.js("(async () => { const p = document.querySelector('video-player'); await p.on_session_new(); return !!p.session_id(); })()")
    objeto = cdp.chama("Runtime.evaluate", expression="document.querySelector('video-player').file_input", returnByValue=False)["result"]["objectId"]
    cdp.chama("DOM.setFileInputFiles", files=[fonte], objectId=objeto)
    plano = cdp.espera("document.querySelector('video-player')._plan?.hidden?.seconds > 0 ? document.querySelector('video-player')._plan : null", 25)
    if not placar.confere("arquivo cortado: upload real identifica o segundo escondido", plano and abs(float(plano["hidden"]["seconds"]) - 1.0) < 0.02, plano): return
    placar.confere("arquivo cortado: plano identifica quadros anteriores ao corte", int(plano["hidden"].get("frames", 0)) > 0)
    pronto = cdp.espera("!document.querySelector('video-player').frag_start_btn.disabled", 25)
    if not placar.confere("arquivo cortado: upload termina antes da fragmentacao", pronto): return
    inicio = len(cdp.eventos)
    cdp.js("document.querySelector('video-player').frag_start_btn.click(), true")
    aberto = cdp.espera("!document.querySelector('video-player').cut_dialog.hidden", 5)
    if not placar.confere("arquivo cortado: fragmentar abre o aviso antes de iniciar", aberto): return
    texto = cdp.js("document.querySelector('video-player').shadowRoot.getElementById('cut-text').textContent")
    placar.confere("arquivo cortado: aviso explica o comeco escondido", "1,000" in texto and "cortado" in texto, texto)
    cdp.js("document.querySelector('video-player').shadowRoot.getElementById('cut-cancel').click(), true")
    placar.confere("arquivo cortado: cancelar fecha o aviso", cdp.espera("document.querySelector('video-player').cut_dialog.hidden", 5))
    cdp.drena()
    jobs = [e.get("params", {}).get("request", {}).get("url", "") for e in cdp.eventos[inicio:]
            if e.get("method") == "Network.requestWillBeSent"
            and any(s in e.get("params", {}).get("request", {}).get("url", "") for s in ("/api/video/prepare-stream/", "/api/video/prepare-dash/", "/api/video/convert/"))]
    st, _, corpo = srv.pedido("GET", "/api/session/get/" + plano["folder"])
    dados = json.loads(corpo)
    placar.confere("arquivo cortado: cancelar nao cria job nem publica formato", not jobs and not dados.get("running") and not dados.get("formats"), jobs)

def exclusao(cdp, srv, placar, principal, outro):
    """Exclui pela UI apenas os videos da copia temporaria; confere tambem a pasta real."""
    raiz = os.path.realpath(os.path.join(srv.web, "hls"))
    pastas = {}
    for sid in (principal, outro):
        pasta = os.path.realpath(os.path.join(raiz, sid))
        if pasta == raiz or os.path.commonpath((raiz, pasta)) != raiz:
            raise Falha("pasta de exclusao fora da biblioteca temporaria")
        pastas[sid] = pasta

    def seletor(sid):
        return '#library-list .library-item[data-session-id="%s"] .library-delete' % sid

    def clica(sid):
        return cdp.js("(() => { const b = document.querySelector('video-player').shadowRoot.querySelector(%s);"
                      " if (!b) return false; b.click(); return true; })()" % json.dumps(seletor(sid)))

    botoes = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot;"
                   " return [...r.querySelectorAll('#library-list .library-item')].map(i => { const b = i.querySelector('.library-delete');"
                   " return !!b && b === i.querySelector('.library-actions').lastElementChild && !!b.getAttribute('aria-label'); }); })()")
    if not placar.confere("exclusao: cada video tem botao acessivel a direita dos formatos", len(botoes or []) == 2 and all(botoes), botoes): return
    placar.confere("exclusao: as duas pastas tem a fonte e os segmentos preparados",
                   all(os.path.isfile(os.path.join(d, "source.mp4")) and os.path.isfile(os.path.join(d, "master.m3u8")) for d in pastas.values()))

    # Captura da biblioteca para conferir o layout, sem depender de videos do repositorio.
    cdp.js("document.querySelector('video-player').shadowRoot.querySelector('.library').scrollIntoView({block:'center'}), 1")
    recorte = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot.querySelector('.library').getBoundingClientRect();"
                     " return {x:r.x + scrollX, y:r.y + scrollY, width:r.width, height:r.height, scale:1}; })()")
    png = cdp.chama("Page.captureScreenshot", format="png", clip=recorte, captureBeyondViewport=True)
    with open(os.path.join(srv.trabalho, "biblioteca.png"), "wb") as f: f.write(base64.b64decode(png["data"]))

    # O video principal continua em reproducao enquanto outra linha e removida.
    clica(outro)
    armado = cdp.js("(() => { const b = document.querySelector('video-player').shadowRoot.querySelector(%s); return {texto:b.textContent,rotulo:b.getAttribute('aria-label')}; })()" % json.dumps(seletor(outro)))
    placar.confere("exclusao: primeiro clique pede confirmacao e preserva a pasta", armado["texto"] == "Confirmar?" and armado["rotulo"].startswith("Confirmar") and os.path.isdir(pastas[outro]), armado)
    expirou = cdp.espera("document.querySelector('video-player').shadowRoot.querySelector(%s).textContent === 'Excluir'" % json.dumps(seletor(outro)), 6)
    placar.confere("exclusao: confirmacao expira sem apagar o video", expirou and os.path.isdir(pastas[outro]))

    # Erro de servidor: a linha e a pasta ficam; o botao volta a aceitar uma tentativa.
    cdp.js("(() => { window._fetch_antes_da_exclusao = window.fetch; window.fetch = (url, op) =>"
           " String(url) === %s ? Promise.resolve(new Response(JSON.stringify({ok:false,error:'falha simulada'}), {status:500}))"
           " : window._fetch_antes_da_exclusao(url, op); return 1; })()" % json.dumps("/api/session/delete/" + outro))
    try:
        clica(outro); clica(outro)
        erro = cdp.espera("document.querySelector('video-player').session_info.textContent.includes('Falha ao excluir: falha simulada')", 5)
        habilitado = cdp.js("!document.querySelector('video-player').shadowRoot.querySelector(%s).disabled" % json.dumps(seletor(outro)))
        placar.confere("exclusao: erro preserva a linha e a pasta e permite tentar de novo", erro and habilitado and os.path.isdir(pastas[outro]))
    finally:
        cdp.js("window.fetch = window._fetch_antes_da_exclusao; delete window._fetch_antes_da_exclusao; 1")

    # O clipe tem so quatro segundos: retoma perto do inicio APOS esperar a confirmacao
    # expirar, para nao confundir fim natural do video com uma pausa causada pela exclusao.
    cdp.js("(() => { const v = document.querySelector('video-player').video; v.currentTime = 0.5; v.play().catch(() => {}); return 1; })()")
    retomou = cdp.espera("(() => { const v = document.querySelector('video-player').video; return !v.paused && v.currentTime > 0.6 && v.currentTime < 1.8; })()", 10)
    placar.confere("exclusao: video principal esta tocando antes de excluir outra linha", retomou)
    origem = cdp.js("document.querySelector('video-player').video.getAttribute('src')")
    clica(outro); clica(outro)
    sumiu = cdp.espera("!document.querySelector('video-player').shadowRoot.querySelector(%s)" % json.dumps(seletor(outro)), 10)
    placar.confere("exclusao: botao remove o outro video e toda a pasta fragmentada", sumiu and not os.path.exists(pastas[outro]))
    atual = cdp.js("(() => { const p = document.querySelector('video-player'); return {id:p.session_id(), tocando:p._library_playing,"
                   " pausado:p.video.paused, src:p.video.getAttribute('src')}; })()")
    placar.confere("exclusao: outro video e a reproducao atual sao preservados", os.path.isdir(pastas[principal]) and atual["id"] == principal
                   and atual["tocando"] == principal and not atual["pausado"] and atual["src"] == origem, atual)

    clica(principal); clica(principal)
    vazia = cdp.espera("(() => { const p = document.querySelector('video-player'); return !p.shadowRoot.querySelector('#library-list .library-item')"
                       " && !p.library_empty.hidden && !p._session_deleting; })()", 10)
    placar.confere("exclusao: ultimo video sai da biblioteca e a pasta inteira e apagada", vazia and not os.path.exists(pastas[principal]))
    liberado = cdp.js("(() => { const p = document.querySelector('video-player'); return p.video.paused && !p.video.getAttribute('src')"
                     " && !p.hls && !p._dash && !p._fonte && !p._quer_tocar && !p.session_id() && p.session_delete_btn.disabled; })()")
    placar.confere("exclusao: video em reproducao e liberado e a selecao fica vazia", liberado)
    st, _, corpo = srv.get("/api/session/list")
    placar.confere("exclusao: nenhuma sessao excluida permanece no servidor", st == 200 and json.loads(corpo).get("sessions") == [])


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=bin_padrao())
    ap.add_argument("--prepbench", default=None)
    ap.add_argument("--trabalho", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "trabalho-tela"))
    ap.add_argument("--porta", type=int, default=1312)
    ap.add_argument("--navegador", default=None)
    ap.add_argument("--pagina", default=None, help="pasta da pagina (padrao: test/appservertester/web)")
    a = ap.parse_args()
    nav = a.navegador or next((n for n in NAVEGADORES if os.path.exists(n)), None)
    if not nav:
        print("tela: nenhum navegador (Edge ou Chrome) encontrado; teste nao rodou"); return 77
    placar = Placar(); proc = None; cdp = None
    perfil = os.path.join(os.path.abspath(a.trabalho), "perfil-navegador")
    try:
        fonte = gera_fonte(a.prepbench or prepbench_padrao(a.bin), os.path.join(os.path.abspath(a.trabalho), "fontes", "fonte_640x360_4s.mp4"), 640, 360, 4.0)
        with Servidor(a.bin, a.trabalho, a.porta, a.pagina) as srv:
            # um video pronto na biblioteca, pelas rotas, em HLS, DASH e DASH VP9
            st, _, corpo = srv.post_json("/api/session/create", {"name": "tela"})
            sid = json.loads(corpo)["id"]
            st, _, corpo = srv.pedido("POST", "/api/video/prepare", open(fonte, "rb").read(),
                                      {"X-Hls-Folder": sid, "X-File-Name": "tela.mp4", "Content-Type": "application/octet-stream"}, tempo=300)
            pasta = json.loads(corpo)["folder"]
            for r in ("/api/video/prepare-stream/" + pasta, "/api/video/prepare-dash/%s/vp9" % pasta):
                st, ev = srv.sse(r)
                if not ev or ev[-1].get("type") != "done": raise Falha("preparo pelas rotas falhou: %s" % ev[-1:])

            # Outro video, com identidade propria: excluir uma linha nao pode atingir a outra.
            fonte2 = gera_fonte(a.prepbench or prepbench_padrao(a.bin), os.path.join(os.path.abspath(a.trabalho), "fontes", "fonte_320x180_2s.mp4"), 320, 180, 2.0)
            st, _, corpo = srv.post_json("/api/session/create", {"name": "outro video"})
            sid2 = json.loads(corpo)["id"]
            st, _, corpo = srv.pedido("POST", "/api/video/prepare", open(fonte2, "rb").read(),
                                      {"X-Hls-Folder": sid2, "X-File-Name": "outro-video-preparado.mp4", "Content-Type": "application/octet-stream"}, tempo=300)
            pasta2 = json.loads(corpo)["folder"]
            st, ev = srv.sse("/api/video/prepare-stream/" + pasta2)
            if not ev or ev[-1].get("type") != "done": raise Falha("preparo do segundo video falhou: %s" % ev[-1:])

            if os.path.exists(perfil): shutil.rmtree(perfil, ignore_errors=True)
            pd = porta_livre()
            proc = subprocess.Popen([nav, "--headless=new", "--remote-debugging-port=%d" % pd, "--user-data-dir=" + perfil,
                                     "--no-first-run", "--no-default-browser-check", "--autoplay-policy=no-user-gesture-required",
                                     "--disable-extensions", "--mute-audio", "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            alvo = None; fim = time.time() + 20
            while time.time() < fim and not alvo:
                try:
                    c = http.client.HTTPConnection("127.0.0.1", pd, timeout=2); c.request("GET", "/json/list")
                    alvo = next((t for t in json.loads(c.getresponse().read()) if t.get("type") == "page"), None); c.close()
                except (OSError, ValueError):
                    time.sleep(0.3)
            if not alvo: raise Falha("o navegador nao abriu a porta de depuracao")
            cdp = CDP(WS(alvo["webSocketDebuggerUrl"]))
            cdp.chama("Runtime.enable"); cdp.chama("Log.enable"); cdp.chama("Page.enable")
            cdp.chama("Emulation.setDeviceMetricsOverride", width=1440, height=1000, deviceScaleFactor=1, mobile=False)
            cdp.chama("Page.navigate", url="http://127.0.0.1:%d/index.html" % a.porta)

            print("-- pagina")
            pronto = cdp.espera("customElements.get('video-player') && document.querySelector('video-player').shadowRoot ? true : false", 20)
            placar.confere("o componente video-player monta", pronto)
            # O teste autentica SO na copia temporaria; o exemplo usa a origem da pagina.
            placar.confere("login do exemplo fechado na copia temporaria", login_na_copia(cdp))
            n = cdp.js("(() => { const P = customElements.get('video-player').prototype; return Object.getOwnPropertyNames(P).length; })()")
            placar.confere("o player tem os metodos de todos os modulos (>= 120 nomes)", (n or 0) >= 120, n)
            # os elementos que o nucleo do player procura por id: a lista vem do proprio video-player.js
            ids = sorted(set(re.findall(r"shadowRoot\.querySelector\('#([A-Za-z0-9_-]+)'\)", open(os.path.join(RAIZ, "test", "appservertester", "web",
                         "components", "ui", "player", "video-player.js"), encoding="utf-8").read())))
            faltam = cdp.js("(() => { const r = document.querySelector('video-player').shadowRoot; return %s.filter(i => !r.getElementById(i)); })()" % json.dumps(ids))
            placar.confere("a montagem tem os %d elementos que o nucleo procura" % len(ids), len(ids) > 50 and faltam == [], faltam)
            itens = cdp.espera("document.querySelector('video-player').shadowRoot.querySelectorAll('#library-list .library-item').length", 15)
            placar.confere("a biblioteca mostra o video preparado", (itens or 0) >= 1, itens)
            botoes = cdp.js("[...document.querySelector('video-player').shadowRoot.querySelectorAll('#library-list .library-item .library-actions button')].map(b => b.textContent)")
            placar.confere("o video tem os botoes HLS, DASH e DASH VP9", all(b in (botoes or []) for b in ("HLS", "DASH", "DASH VP9")), botoes)

            print("-- reabertura da saida salva")
            reabre_saida_salva(cdp, srv, placar, pasta)
            for rot, botao in (("HLS", "HLS"), ("DASH (H.264)", "DASH"), ("DASH VP9", "DASH VP9")):
                print("-- " + rot)
                toca(cdp, placar, rot, botao)
            print("-- exclusao pela biblioteca")
            exclusao(cdp, srv, placar, pasta, pasta2)
            print("-- aviso de arquivo cortado")
            aviso_arquivo_cortado(cdp, srv, placar, a.prepbench or prepbench_padrao(a.bin), a.trabalho)
            cdp.drena()
            erros = cdp.erros()
            placar.confere("nenhum erro no console nem excecao na pagina", not erros, erros[:5])
            placar.confere("servidor continua de pe", srv.vivo())
    except (Falha, OSError, ValueError) as e:
        placar.confere("ambiente do teste", False, e)
    finally:
        fecha_navegador(proc, cdp)
    return placar.resumo("tela")


def fecha_navegador(proc, cdp):
    """Fecha o navegador inteiro. So o terminate() do processo lancado nao basta: no Windows os
    processos filhos do Edge ficavam vivos, segurando o perfil, e o proximo teste nao abria."""
    if not proc: return
    if cdp:
        try: cdp.chama("Browser.close")
        except (Falha, OSError): pass
    try:
        proc.wait(10)
    except subprocess.TimeoutExpired:
        if os.name == "nt": subprocess.run(["taskkill", "/T", "/F", "/PID", str(proc.pid)], capture_output=True)
        else: proc.kill()
        proc.wait(10)

if __name__ == "__main__":
    sys.exit(main())
