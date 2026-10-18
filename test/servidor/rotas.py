#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Teste de rotas: o servidor de teste inteiro, pelo HTTP, como a pagina usa (RELEASE.html, item 2.4.3).
#  Era o roteiro feito a mao na Fase 1 (upload, preparo em HLS e DASH, conversao, erros), que nao
#  estava no repositorio. Aqui cada resposta e conferida pelo que deveria ser -- nao contra uma
#  captura antiga --, e as fontes sao geradas (prepbench --gera), sem arquivo de fora.
#
#  uso: python rotas.py [--bin <pasta dos binarios>] [--trabalho <pasta>] [--porta N] [--grava <pasta>]
#    --bin       onde estao o appservertester e os plugins (padrao: x64/Release no Windows,
#                ~/build/appserver-fase4 no Linux)
#    --grava     guarda as respostas normalizadas (para comparar dois builds com compara.py)
#  Saida: uma linha por verificacao e o resumo; codigo 0 so se tudo passou.

import argparse, json, os, re, sys, xml.etree.ElementTree as ET
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from servidor import Servidor, Placar, Falha, gera_fonte, bin_padrao, prepbench_padrao

API = "/api"

def eventos_de(ev, tipo): return [e for e in ev if e.get("type") == tipo]

def ordem_ok(ev):
    """start primeiro, done ou error por ultimo, e nada depois dele."""
    tipos = [e.get("type") for e in ev if e.get("type") != "progress"]
    return bool(tipos) and tipos[0] == "start" and tipos[-1] in ("done", "error") and tipos.count("done") + tipos.count("error") == 1

def baixa(srv, url):
    st, cab, corpo = srv.get(url)
    return st, corpo

def confere_hls(srv, pl, ev, pasta, placar, rot, plano):
    placar.confere(rot + " HLS: ordem dos eventos", ordem_ok(ev), [e.get("type") for e in ev][:12])
    placar.confere(rot + " HLS: sem erro", not eventos_de(ev, "error"), eventos_de(ev, "error"))
    ini = (eventos_de(ev, "start") or [{}])[0]; fim = (eventos_de(ev, "done") or [{}])[0]
    n = len(plano.get("tracks", []))
    placar.confere(rot + " HLS: uma pista por degrau do plano", ini.get("total") == n and len(eventos_de(ev, "track-start")) == n
                   and len(eventos_de(ev, "track-done")) == n, (ini.get("total"), n))
    st, master = baixa(srv, fim.get("playlist", "/x"))
    if not placar.confere(rot + " HLS: master.m3u8 servido", st == 200 and master.startswith(b"#EXTM3U"), st): return
    master = master.decode("utf-8", "replace")
    variantes = [l for l in master.splitlines() if l and not l.startswith("#")]
    audios = re.findall(r'#EXT-X-MEDIA:TYPE=AUDIO[^\n]*URI="([^"]+)"', master)
    placar.confere(rot + " HLS: master lista as variantes", len(variantes) == n, variantes)
    placar.confere(rot + " HLS: master tem faixa de audio", len(audios) >= 1, audios)
    base = fim["playlist"].rsplit("/", 1)[0] + "/"
    segs, durs, faltam = 0, [], []
    for p in variantes + audios:
        st, txt = baixa(srv, base + p)
        if st != 200: faltam.append(p); continue
        txt = txt.decode("utf-8", "replace")
        d = sum(float(x) for x in re.findall(r"#EXTINF:([0-9.]+)", txt)); durs.append((p, d))
        init = re.findall(r'#EXT-X-MAP:URI="([^"]+)"', txt)
        for s in init + [l for l in txt.splitlines() if l and not l.startswith("#")]:
            st2, corpo = baixa(srv, base + s); segs += 1
            if st2 != 200 or not corpo: faltam.append(s)
    placar.confere(rot + " HLS: toda playlist e todo segmento servidos (%d)" % segs, not faltam, faltam[:5])
    dur = plano.get("duration", 0)
    placar.confere(rot + " HLS: soma dos EXTINF = duracao do plano (+-0,5 s)", durs and all(abs(d - dur) <= 0.5 for _, d in durs), (dur, durs))
    # Range nos estaticos (item 2.1.x): 206 com o pedaco certo
    s0 = [l for l in (baixa(srv, base + variantes[0])[1].decode()).splitlines() if l and not l.startswith("#")][0]
    st, cab, parte = srv.get(base + s0, {"Range": "bytes=0-99"})
    st_t, inteiro = baixa(srv, base + s0)
    placar.confere(rot + " HLS: Range devolve 206 com os 100 primeiros bytes", st == 206 and parte == inteiro[:100], (st, len(parte)))

def confere_dash(srv, ev, placar, rot, plano):
    placar.confere(rot + " DASH VP9: ordem dos eventos", ordem_ok(ev), [e.get("type") for e in ev][:12])
    placar.confere(rot + " DASH VP9: sem erro", not eventos_de(ev, "error"), eventos_de(ev, "error"))
    fim = (eventos_de(ev, "done") or [{}])[0]
    url = fim.get("manifest") or fim.get("playlist") or fim.get("mpd") or ""
    if not url:
        pasta = plano["folder"]; url = "/hls/%s/manifest-vp9.mpd" % pasta
    st, mpd = baixa(srv, url)
    if not placar.confere(rot + " DASH VP9: manifesto servido", st == 200, (url, st)): return
    try:
        raiz = ET.fromstring(mpd)
    except ET.ParseError as e:
        placar.confere(rot + " DASH VP9: manifesto e XML valido", False, e); return
    ns = {"m": raiz.tag.split("}")[0].strip("{")} if raiz.tag.startswith("{") else {}
    reps = raiz.findall(".//m:Representation", ns) if ns else raiz.findall(".//Representation")
    video = [r for r in reps if (r.get("mimeType") or "").startswith("video") or r.get("width")]
    placar.confere(rot + " DASH VP9: uma representacao de video por degrau", len(video) == len(plano.get("tracks", [])), len(video))
    placar.confere(rot + " DASH VP9: tem audio", len(reps) > len(video), len(reps) - len(video))

def confere_conversao(srv, ev, placar, rot, codec):
    placar.confere(rot + " conversao %s: ordem e sem erro" % codec, ordem_ok(ev) and not eventos_de(ev, "error"), ev[-1:] if ev else ev)
    fim = (eventos_de(ev, "done") or [{}])[0]
    st, corpo = baixa(srv, fim.get("file", "/x"))
    placar.confere(rot + " conversao %s: arquivo servido e e MP4 (ftyp)" % codec, st == 200 and len(corpo) > 1000 and corpo[4:8] == b"ftyp",
                   (st, len(corpo), corpo[4:8]))

def caso(srv, placar, rot, fonte, corte, grava):
    print("-- caso %s (%s%s)" % (rot, os.path.basename(fonte), ", cutFiles=" + corte if corte else ""))
    st, _, corpo = srv.post_json(API + "/session/create", {"name": rot})
    sid = json.loads(corpo or b"{}").get("id", "")
    placar.confere(rot + " session/create", st == 200 and sid, (st, corpo[:200]))
    if corte:
        st, _, corpo = srv.post_json(API + "/session/config/" + sid, {"cutFiles": corte})
        placar.confere(rot + " session/config cutFiles=" + corte, st == 200, (st, corpo[:200]))
    dados = open(fonte, "rb").read()
    st, _, corpo = srv.pedido("POST", API + "/video/prepare", dados, {"X-Hls-Folder": sid, "X-File-Name": os.path.basename(fonte),
                                                                      "Content-Type": "application/octet-stream"}, tempo=300)
    try: plano = json.loads(corpo)
    except ValueError: plano = {}
    if not placar.confere(rot + " video/prepare devolve o plano", st == 200 and plano.get("folder") and plano.get("tracks"), (st, corpo[:300])):
        return None
    pasta = plano["folder"]
    placar.confere(rot + " plano: duracao e tamanho da fonte", abs(plano.get("duration", 0) - grava["seg"]) <= 0.1 and
                   plano.get("width") == grava["w"] and plano.get("height") == grava["h"], (plano.get("duration"), plano.get("width"), plano.get("height")))
    placar.confere(rot + " plano: fonte com audio AAC", (plano.get("source") or {}).get("acodec") == "aac", plano.get("source"))
    res = {"plano": plano}
    st, ev = srv.sse(API + "/video/prepare-stream/" + pasta); res["hls"] = ev
    placar.confere(rot + " prepare-stream status 200", st == 200, st)
    confere_hls(srv, None, ev, pasta, placar, rot, plano)
    st, ev = srv.sse(API + "/video/prepare-dash/%s/vp9" % pasta); res["dashvp9"] = ev
    confere_dash(srv, ev, placar, rot, plano)
    for codec in ("h265", "h264"):
        st, ev = srv.sse(API + "/video/convert/%s/%s" % (pasta, codec)); res["conv" + codec] = ev
        confere_conversao(srv, ev, placar, rot, codec)
    st, ev = srv.sse(API + "/video/convert/%s/xyz" % pasta); res["convxyz"] = ev
    placar.confere(rot + " conversao com codec desconhecido da erro", len(ev) == 1 and ev[0].get("type") == "error", ev)
    st, _, corpo = srv.get(API + "/session/get/" + pasta)
    try: sessao = json.loads(corpo)
    except ValueError: sessao = {}
    res["sessao"] = sessao
    placar.confere(rot + " session/get tem os tres formatos", all(k in (sessao.get("formats") or {}) for k in ("hls", "dash", "dash-vp9")),
                   sessao.get("formats"))
    placar.confere(rot + " servidor continua de pe", srv.vivo())
    return pasta, res

# ---- gravacao normalizada (para comparar builds) -------------------------------------------------
def normaliza(obj):
    t = json.dumps(obj, sort_keys=True, ensure_ascii=False, indent=1)
    t = re.sub(r'"elapsed": [0-9.]+', '"elapsed": X', t)
    t = re.sub(r'"(created|updated)": "[^"]*"', r'"\1": "D"', t)
    t = re.sub(r'"memory": \{[^}]*\}', '"memory": {}', t)
    t = re.sub(r'"encoder": "[^"]*"', '"encoder": "E"', t)
    return t

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=bin_padrao())
    ap.add_argument("--prepbench", default=None)
    ap.add_argument("--trabalho", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "trabalho"))
    ap.add_argument("--porta", type=int, default=1311)
    ap.add_argument("--grava", default=None)
    a = ap.parse_args()
    pb = a.prepbench or prepbench_padrao(a.bin)
    fontes = os.path.join(a.trabalho, "fontes")
    F = [("A", dict(w=640, h=360, seg=4.0), ""), ("B", dict(w=1280, h=720, seg=3.0), ""), ("C", dict(w=1280, h=720, seg=3.0), "smart")]
    placar = Placar(); capturas = {}
    try:
        for rot, g, _ in F:
            g["arq"] = gera_fonte(pb, os.path.join(fontes, "fonte_%dx%d_%gs.mp4" % (g["w"], g["h"], g["seg"])), g["w"], g["h"], g["seg"])
        with Servidor(a.bin, a.trabalho, a.porta) as srv:
            pastas = []
            for rot, g, corte in F:
                r = caso(srv, placar, rot, g["arq"], corte, g)
                if r: pastas.append(r[0]); capturas[rot] = r[1]
            print("-- erros e listas")
            st, ev = srv.sse(API + "/video/prepare-stream/naoexiste"); capturas["erro.hls"] = ev
            placar.confere("prepare-stream de pasta sem fonte da um erro", len(ev) == 1 and ev[0].get("type") == "error", ev)
            st, ev = srv.sse(API + "/video/prepare-dash/naoexiste/av1"); capturas["erro.dash"] = ev
            placar.confere("prepare-dash de pasta sem fonte da um erro", len(ev) == 1 and ev[0].get("type") == "error", ev)
            st, _, corpo = srv.get(API + "/session/list")
            try: lista = json.loads(corpo).get("sessions", [])
            except ValueError: lista = []
            ids = {s.get("id") for s in lista}
            placar.confere("session/list traz as sessoes do teste", all(p in ids for p in pastas), (sorted(ids), pastas))
            st, _, _ = srv.get(API + "/rota-que-nao-existe")
            placar.confere("rota desconhecida nao da 200", st != 200, st)
            st, _, _ = srv.get("/arquivo-que-nao-existe.txt")
            placar.confere("arquivo estatico inexistente da 404", st == 404, st)
            placar.confere("servidor continua de pe no fim", srv.vivo())
    except Falha as e:
        placar.confere("ambiente do teste", False, e)
    if a.grava:
        os.makedirs(a.grava, exist_ok=True)
        for k, v in capturas.items():
            if isinstance(v, dict):
                for kk, vv in v.items():
                    open(os.path.join(a.grava, "%s.%s.json" % (k, kk)), "w", encoding="utf-8").write(normaliza(vv))
            else:
                open(os.path.join(a.grava, "%s.json" % k), "w", encoding="utf-8").write(normaliza(v))
    return placar.resumo("rotas")

if __name__ == "__main__":
    sys.exit(main())
