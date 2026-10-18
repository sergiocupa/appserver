#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Linha de base do preparo de video (RELEASE.html, item 2.2.1): roda o prepbench (um caso por
#  processo) sobre a matriz fontes x formatos, repete, e monta a tabela com mediana, minimo e
#  maximo. O resultado vai tambem para resultados/<data>_<maquina>.json, para comparar antes e
#  depois de uma mudanca (--compara <arquivo.json>).
#
#  uso: python test/prepbench/prepbench.py [--repete N] [--so rotulo,...] [--exe caminho] [--compara anterior.json]
#
#  As fontes sao videos da biblioteca do servidor de teste (test/appservertester/web/hls/<id>/source.mp4),
#  ditos em FONTES abaixo; a de 360p e gerada uma vez a partir da de 1080p (prepbench --reduz) e
#  fica na pasta de trabalho. Fonte que nao existe nesta maquina e pulada, com aviso.

import json, os, platform, statistics, subprocess, sys, tempfile, time

AQUI = os.path.dirname(os.path.abspath(__file__))
RAIZ = os.path.normpath(os.path.join(AQUI, "..", ".."))
BIB = os.path.join(RAIZ, "test", "appservertester", "web", "hls")

# rotulo -> (arquivo, formatos). O AV1 so nas curtas: leva perto de seis vezes o tempo do video.
FONTES = [
    ("360p 10 s",   "<reduz 3003ca0f1359a257 640 360>", ["hls", "dash-vp9", "dash-av1", "mp4-h264"]),
    ("1080p 10 s",  os.path.join(BIB, "3003ca0f1359a257", "source.mp4"), ["hls", "dash-vp9", "dash-av1", "mp4-h264"]),
    ("4K 20 s",     os.path.join(BIB, "98652b380317f30a", "source.mp4"), ["hls", "dash-vp9", "mp4-h264"]),
    ("1080p 3:51",  os.path.join(BIB, "29ae719e3df1e2bd", "source.mp4"), ["hls", "dash-vp9"]),
]

def acha_exe(arg):
    if arg: return arg
    for c in (os.path.join(RAIZ, "x64", "Release", "prepbench.exe"),
              os.path.expanduser("~/build/appserver-fase4/prepbench"),
              os.path.join(RAIZ, "build", "prepbench")):
        if os.path.isfile(c): return c
    sys.exit("prepbench nao encontrado: compile test/prepbench (Visual Studio ou CMake) ou passe --exe")

def maquina():
    m = {"sistema": platform.platform(), "cpu": platform.processor() or platform.machine(), "nucleos_logicos": os.cpu_count()}
    try:
        if os.name == "nt":
            import ctypes
            class MS(ctypes.Structure):
                _fields_ = [("l", ctypes.c_ulong), ("carga", ctypes.c_ulong), ("total", ctypes.c_ulonglong), ("livre", ctypes.c_ulonglong),
                            ("a", ctypes.c_ulonglong), ("b", ctypes.c_ulonglong), ("c", ctypes.c_ulonglong), ("d", ctypes.c_ulonglong), ("e", ctypes.c_ulonglong)]
            s = MS(); s.l = ctypes.sizeof(MS); ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(s))
            m["ram_gb"] = round(s.total / 2**30, 1); m["ram_livre_gb"] = round(s.livre / 2**30, 1)
        else:
            info = dict(l.split(":", 1) for l in open("/proc/meminfo") if ":" in l)
            m["ram_gb"] = round(int(info["MemTotal"].split()[0]) / 2**20, 1); m["ram_livre_gb"] = round(int(info["MemAvailable"].split()[0]) / 2**20, 1)
    except Exception:
        pass
    return m

def roda(exe, args):
    p = subprocess.run([exe] + args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
    for l in p.stdout.splitlines():
        if l.startswith("PREPBENCH "): return json.loads(l[10:])
    return {"rc": p.returncode, "erro": "sem linha de resultado"}

def fonte_real(exe, trabalho, arq):
    if not arq.startswith("<reduz "): return arq
    _, sid, w, h = arq.strip("<>").split()
    de = os.path.join(BIB, sid, "source.mp4"); para = os.path.join(trabalho, "fonte_%s_%sx%s.mp4" % (sid, w, h))
    if not os.path.isfile(para) and os.path.isfile(de):
        r = roda(exe, ["--reduz", de, para, w, h])
        if r.get("rc") != 0: print("  aviso: nao gerou a fonte reduzida (%s)" % r)
    return para

USO = """uso: prepbench.py [--repete N] [--so "rotulo,rotulo"] [--formatos hls,dash-vp9,...] [--exe caminho] [--compara anterior.json]
  sem opcoes roda a matriz inteira (perto de 15 min com CPU cheia)
  rotulos: %s
  formatos: hls, dash-vp9, dash-av1, mp4-h264""" % ", ".join('"%s"' % r for r, _, _ in FONTES)

def main():
    a = sys.argv[1:]
    if "-h" in a or "--help" in a: print(USO); return
    def opc(nome, padrao=None):
        if nome in a: i = a.index(nome); v = a[i + 1]; del a[i:i + 2]; return v
        return padrao
    repete = int(opc("--repete", "2")); so = opc("--so"); exe = acha_exe(opc("--exe")); anterior = opc("--compara")
    formatos = opc("--formatos")
    if a: sys.exit("opcao desconhecida: %s\n%s" % (" ".join(a), USO))   # nada roda por engano
    trabalho = os.path.join(tempfile.gettempdir(), "prepbench_trabalho"); os.makedirs(trabalho, exist_ok=True)
    casos = [(r, f, [x for x in fmts if not formatos or x in formatos.split(",")]) for (r, f, fmts) in FONTES if not so or r in so.split(",")]

    resultados = []
    inicio = time.time()
    for rot, arq, fmts in casos:
        arq = fonte_real(exe, trabalho, arq)
        if not os.path.isfile(arq): print("  pulado: %s (%s nao existe nesta maquina)" % (rot, arq)); continue
        for fmt in fmts:
            for k in range(repete):
                r = roda(exe, [arq, fmt, trabalho]); r["rotulo"] = rot; r["formato"] = fmt; r["rodada"] = k + 1
                r["fonte_bytes"] = os.path.getsize(arq)
                resultados.append(r)
                print("  %-11s %-9s rodada %d: %s" % (rot, fmt, k + 1,
                      "%.1f s, %.2f nucleos, pico %.0f MB, saida %.1f MB" % (r["tempo_s"], r["nucleos"], r["pico_mb"], r["saida_mb"]) if r.get("rc") == 0 else "FALHOU: %s" % r.get("erro")), flush=True)
                if k == 0 and r.get("escada"):   # a escada depende da fonte (bitrate, codec): fica no resultado
                    print("              fonte com %s kbps de video e audio %s a %s kbps; pistas (nome LxA kbps): %s" % (
                          r.get("fonte_video_kbps"), r.get("fonte_audio") or "-", r.get("fonte_audio_kbps"), r["escada"]), flush=True)

    # tabela: mediana, minimo e maximo por caso
    print()
    print("| Caso | Fonte | Pistas | Tempo de preparo | x duracao | Nucleos | Pico de memoria | Saida | Encoder |")
    print("|---|---|---|---|---|---|---|---|---|")
    grupos = {}
    for r in resultados: grupos.setdefault((r["rotulo"], r["formato"]), []).append(r)
    for (rot, fmt), rs in grupos.items():
        ok = [r for r in rs if r.get("rc") == 0]
        if not ok: print("| %s | %s | - | falhou | | | | | |" % (fmt, rot)); continue
        t = [r["tempo_s"] for r in ok]; m = [r["pico_mb"] for r in ok]; n = [r["nucleos"] for r in ok]
        r0 = ok[0]
        print("| %s | %s, %dx%d, %.1f s | %d | %.1f s (%.1f a %.1f) | %.2f | %.1f | %.0f MB (%.0f a %.0f) | %.1f MB | %s |" % (
            fmt, rot, r0["largura"], r0["altura"], r0["duracao_s"], r0["pistas"], statistics.median(t), min(t), max(t),
            statistics.median(t) / r0["duracao_s"] if r0["duracao_s"] else 0, statistics.median(n),
            statistics.median(m), min(m), max(m), r0["saida_mb"], (r0.get("encoder") or "").split(" | ")[0]))
    print("\n%d rodadas em %.0f s" % (len(resultados), time.time() - inicio))

    os.makedirs(os.path.join(AQUI, "resultados"), exist_ok=True)
    nome = os.path.join(AQUI, "resultados", "%s_%s.json" % (time.strftime("%Y-%m-%d_%H%M"), platform.node()))
    json.dump({"maquina": maquina(), "repete": repete, "resultados": resultados}, open(nome, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
    print("resultado salvo em", os.path.relpath(nome, RAIZ))

    if anterior:
        antes = json.load(open(anterior, encoding="utf-8"))["resultados"]
        ga = {}
        for r in antes:
            if r.get("rc") == 0: ga.setdefault((r["rotulo"], r["formato"]), []).append(r)
        print("\n| Caso | Pistas antes | Pistas agora | Tempo antes | Tempo agora | Pico antes | Pico agora | Saida antes | Saida agora |")
        print("|---|---|---|---|---|---|---|---|---|")
        for k, rs in grupos.items():
            ok = [r for r in rs if r.get("rc") == 0]
            if k in ga and ok:
                print("| %s %s | %d | %d | %.1f s | %.1f s | %.0f MB | %.0f MB | %.1f MB | %.1f MB |" % (k[1], k[0], ga[k][0]["pistas"], ok[0]["pistas"],
                      statistics.median([r["tempo_s"] for r in ga[k]]), statistics.median([r["tempo_s"] for r in ok]),
                      statistics.median([r["pico_mb"] for r in ga[k]]), statistics.median([r["pico_mb"] for r in ok]),
                      statistics.median([r["saida_mb"] for r in ga[k]]), statistics.median([r["saida_mb"] for r in ok])))

if __name__ == "__main__":
    main()
