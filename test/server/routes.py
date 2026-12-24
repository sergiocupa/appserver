#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Teste de rotas: o servidor de teste inteiro, pelo HTTP, como a pagina usa (RELEASE.html, item 2.4.3).
#  Era o roteiro feito a mao na Fase 1 (upload, preparo em HLS e DASH, conversao, erros), que nao
#  estava no repositorio. Aqui cada resposta e conferida pelo que deveria ser -- nao contra uma
#  captura antiga --, e as fontes sao geradas (prepbench --generate), sem arquivo de fora.
#
#  uso: python routes.py [--bin <pasta dos binarios>] [--workdir <pasta>] [--port N] [--record <pasta>]
#    --bin       onde estao o appservertester e os plugins (padrao: x64/Release no Windows,
#                ~/build/appserver-fase4 no Linux)
#    --record     guarda as respostas normalizadas (para comparar dois builds com compara.py)
#  Saida: uma linha por verificacao e o resumo; codigo 0 so se tudo passou.

import argparse, json, os, re, sys, xml.etree.ElementTree as ET
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from server import Server, Scoreboard, Failure, generate_source, default_bin, default_prepbench

API = "/api"

def events_of(ev, kind): return [e for e in ev if e.get("type") == kind]

def order_ok(ev):
    """start primeiro, done ou error por ultimo, e nada depois dele."""
    kinds = [e.get("type") for e in ev if e.get("type") != "progress"]
    return bool(kinds) and kinds[0] == "start" and kinds[-1] in ("done", "error") and kinds.count("done") + kinds.count("error") == 1

def drop_low(srv, url):
    st, hdr, body = srv.get(url)
    return st, body

def check_hls(srv, pl, ev, folder, scoreboard, rot, plan):
    scoreboard.check(rot + " HLS: order of events", order_ok(ev), [e.get("type") for e in ev][:12])
    scoreboard.check(rot + " HLS: no error", not events_of(ev, "error"), events_of(ev, "error"))
    ini = (events_of(ev, "start") or [{}])[0]; end = (events_of(ev, "done") or [{}])[0]
    n = len(plan.get("tracks", []))
    scoreboard.check(rot + " HLS: one track per step of the plan", ini.get("total") == n and len(events_of(ev, "track-start")) == n
                   and len(events_of(ev, "track-done")) == n, (ini.get("total"), n))
    st, master = drop_low(srv, end.get("playlist", "/x"))
    if not scoreboard.check(rot + " HLS: master.m3u8 servido", st == 200 and master.startswith(b"#EXTM3U"), st): return
    master = master.decode("utf-8", "replace")
    variantes = [l for l in master.splitlines() if l and not l.startswith("#")]
    audios = re.findall(r'#EXT-X-MEDIA:TYPE=AUDIO[^\n]*URI="([^"]+)"', master)
    scoreboard.check(rot + " HLS: master lists the variants", len(variantes) == n, variantes)
    scoreboard.check(rot + " HLS: master has an audio track", len(audios) >= 1, audios)
    base = end["playlist"].rsplit("/", 1)[0] + "/"
    segs, durs, remaining = 0, [], []
    for p in variantes + audios:
        st, txt = drop_low(srv, base + p)
        if st != 200: remaining.append(p); continue
        txt = txt.decode("utf-8", "replace")
        d = sum(float(x) for x in re.findall(r"#EXTINF:([0-9.]+)", txt)); durs.append((p, d))
        init = re.findall(r'#EXT-X-MAP:URI="([^"]+)"', txt)
        for s in init + [l for l in txt.splitlines() if l and not l.startswith("#")]:
            st2, body = drop_low(srv, base + s); segs += 1
            if st2 != 200 or not body: remaining.append(s)
    scoreboard.check(rot + " HLS: every playlist and every segment served (%d)" % segs, not remaining, remaining[:5])
    dur = plan.get("duration", 0)
    scoreboard.check(rot + " HLS: sum of EXTINF = duration of the plan (+-0.5 s)", durs and all(abs(d - dur) <= 0.5 for _, d in durs), (dur, durs))
    # Range nos estaticos (item 2.1.x): 206 com o pedaco certo
    s0 = [l for l in (drop_low(srv, base + variantes[0])[1].decode()).splitlines() if l and not l.startswith("#")][0]
    st, hdr, part = srv.get(base + s0, {"Range": "bytes=0-99"})
    st_t, whole = drop_low(srv, base + s0)
    scoreboard.check(rot + " HLS: Range returns 206 with the first 100 bytes", st == 206 and part == whole[:100], (st, len(part)))

def check_dash(srv, ev, scoreboard, rot, plan):
    scoreboard.check(rot + " DASH VP9: order of events", order_ok(ev), [e.get("type") for e in ev][:12])
    scoreboard.check(rot + " DASH VP9: no error", not events_of(ev, "error"), events_of(ev, "error"))
    end = (events_of(ev, "done") or [{}])[0]
    url = end.get("manifest") or end.get("playlist") or end.get("mpd") or ""
    if not url:
        folder = plan["folder"]; url = "/hls/%s/manifest-vp9.mpd" % folder
    st, mpd = drop_low(srv, url)
    if not scoreboard.check(rot + " DASH VP9: manifesto servido", st == 200, (url, st)): return
    try:
        root = ET.fromstring(mpd)
    except ET.ParseError as e:
        scoreboard.check(rot + " DASH VP9: manifesto e XML valido", False, e); return
    ns = {"m": root.tag.split("}")[0].strip("{")} if root.tag.startswith("{") else {}
    reps = root.findall(".//m:Representation", ns) if ns else root.findall(".//Representation")
    video = [r for r in reps if (r.get("mimeType") or "").startswith("video") or r.get("width")]
    scoreboard.check(rot + " DASH VP9: one video representation per step", len(video) == len(plan.get("tracks", [])), len(video))
    scoreboard.check(rot + " DASH VP9: has audio", len(reps) > len(video), len(reps) - len(video))

def check_conversion(srv, ev, scoreboard, rot, codec):
    scoreboard.check(rot + " conversion %s: order and no error" % codec, order_ok(ev) and not events_of(ev, "error"), ev[-1:] if ev else ev)
    end = (events_of(ev, "done") or [{}])[0]
    st, body = drop_low(srv, end.get("file", "/x"))
    scoreboard.check(rot + " conversion %s: file served and it is MP4 (ftyp)" % codec, st == 200 and len(body) > 1000 and body[4:8] == b"ftyp",
                   (st, len(body), body[4:8]))

def case_name(srv, scoreboard, rot, source, cut, record):
    print("-- case %s (%s%s)" % (rot, os.path.basename(source), ", cutFiles=" + cut if cut else ""))
    st, _, body = srv.post_json(API + "/session/create", {"name": rot})
    sid = json.loads(body or b"{}").get("id", "")
    scoreboard.check(rot + " session/create", st == 200 and sid, (st, body[:200]))
    if cut:
        st, _, body = srv.post_json(API + "/session/config/" + sid, {"cutFiles": cut})
        scoreboard.check(rot + " session/config cutFiles=" + cut, st == 200, (st, body[:200]))
    data = open(source, "rb").read()
    st, _, body = srv.request_("POST", API + "/video/prepare", data, {"X-Hls-Folder": sid, "X-File-Name": os.path.basename(source),
                                                                      "Content-Type": "application/octet-stream"}, elapsed=300)
    try: plan = json.loads(body)
    except ValueError: plan = {}
    if not scoreboard.check(rot + " video/prepare returns the plan", st == 200 and plan.get("folder") and plan.get("tracks"), (st, body[:300])):
        return None
    folder = plan["folder"]
    scoreboard.check(rot + " plan: duration and size of the source", abs(plan.get("duration", 0) - record["seg"]) <= 0.1 and
                   plan.get("width") == record["w"] and plan.get("height") == record["h"], (plan.get("duration"), plan.get("width"), plan.get("height")))
    scoreboard.check(rot + " plan: source with AAC audio", (plan.get("source") or {}).get("acodec") == "aac", plan.get("source"))
    res = {"plan": plan}
    st, ev = srv.sse(API + "/video/prepare-stream/" + folder); res["hls"] = ev
    scoreboard.check(rot + " prepare-stream status 200", st == 200, st)
    check_hls(srv, None, ev, folder, scoreboard, rot, plan)
    st, ev = srv.sse(API + "/video/prepare-dash/%s/vp9" % folder); res["dashvp9"] = ev
    check_dash(srv, ev, scoreboard, rot, plan)
    for codec in ("h265", "h264"):
        st, ev = srv.sse(API + "/video/convert/%s/%s" % (folder, codec)); res["conv" + codec] = ev
        check_conversion(srv, ev, scoreboard, rot, codec)
    st, ev = srv.sse(API + "/video/convert/%s/xyz" % folder); res["convxyz"] = ev
    scoreboard.check(rot + " conversion with unknown codec gives an error", len(ev) == 1 and ev[0].get("type") == "error", ev)
    st, _, body = srv.get(API + "/session/get/" + folder)
    try: session = json.loads(body)
    except ValueError: session = {}
    res["session"] = session
    scoreboard.check(rot + " session/get has the three formats", all(k in (session.get("formats") or {}) for k in ("hls", "dash", "dash-vp9")),
                   session.get("formats"))
    scoreboard.check(rot + " server still standing", srv.live_())
    return folder, res

# ---- gravacao normalizada (para comparar builds) -------------------------------------------------
def normalize(obj):
    t = json.dumps(obj, sort_keys=True, ensure_ascii=False, indent=1)
    t = re.sub(r'"elapsed": [0-9.]+', '"elapsed": X', t)
    t = re.sub(r'"(created|updated)": "[^"]*"', r'"\1": "D"', t)
    t = re.sub(r'"memory": \{[^}]*\}', '"memory": {}', t)
    t = re.sub(r'"encoder": "[^"]*"', '"encoder": "E"', t)
    return t

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bin", default=default_bin())
    ap.add_argument("--prepbench", default=None)
    ap.add_argument("--workdir", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "workdir"))
    ap.add_argument("--port", type=int, default=1311)
    ap.add_argument("--record", default=None)
    a = ap.parse_args()
    pb = a.prepbench or default_prepbench(a.bin)
    sources = os.path.join(a.workdir, "sources")
    F = [("A", dict(w=640, h=360, seg=4.0), ""), ("B", dict(w=1280, h=720, seg=3.0), ""), ("C", dict(w=1280, h=720, seg=3.0), "smart")]
    scoreboard = Scoreboard(); captures = {}
    try:
        for rot, g, _ in F:
            g["fname"] = generate_source(pb, os.path.join(sources, "fonte_%dx%d_%gs.mp4" % (g["w"], g["h"], g["seg"])), g["w"], g["h"], g["seg"])
        with Server(a.bin, a.workdir, a.port) as srv:
            folders = []
            for rot, g, cut in F:
                r = case_name(srv, scoreboard, rot, g["fname"], cut, g)
                if r: folders.append(r[0]); captures[rot] = r[1]
            print("-- errors and lists")
            st, ev = srv.sse(API + "/video/prepare-stream/naoexiste"); captures["error.hls"] = ev
            scoreboard.check("prepare-stream of a folder without source gives an error", len(ev) == 1 and ev[0].get("type") == "error", ev)
            st, ev = srv.sse(API + "/video/prepare-dash/naoexiste/av1"); captures["error.dash"] = ev
            scoreboard.check("prepare-dash of a folder without source gives an error", len(ev) == 1 and ev[0].get("type") == "error", ev)
            st, _, body = srv.get(API + "/session/list")
            try: items_list = json.loads(body).get("sessions", [])
            except ValueError: items_list = []
            ids = {s.get("id") for s in items_list}
            scoreboard.check("session/list brings the sessions of the test", all(p in ids for p in folders), (sorted(ids), folders))
            st, _, _ = srv.get(API + "/route-that-does-not-exist")
            scoreboard.check("unknown route does not give 200", st != 200, st)
            st, _, _ = srv.get("/file-that-does-not-exist.txt")
            scoreboard.check("missing static file gives 404", st == 404, st)
            scoreboard.check("server still standing at the end", srv.live_())
    except Failure as e:
        scoreboard.check("test environment", False, e)
    if a.record:
        os.makedirs(a.record, exist_ok=True)
        for k, v in captures.items():
            if isinstance(v, dict):
                for kk, vv in v.items():
                    open(os.path.join(a.record, "%s.%s.json" % (k, kk)), "w", encoding="utf-8").write(normalize(vv))
            else:
                open(os.path.join(a.record, "%s.json" % k), "w", encoding="utf-8").write(normalize(v))
    return scoreboard.summary("routes")

if __name__ == "__main__":
    sys.exit(main())
