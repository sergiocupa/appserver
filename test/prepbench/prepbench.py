#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#
#  Linha de base do preparo de video (RELEASE.html, item 2.2.1): roda o prepbench (um caso por
#  processo) sobre a matriz fontes x formatos, repete, e monta a tabela com mediana, minimo e
#  maximo. O resultado vai tambem para resultados/<data>_<maquina>.json, para comparar antes e
#  depois de uma mudanca (--compare <arquivo.json>).
#
#  uso: python test/prepbench/prepbench.py [--repeat N] [--only rotulo,...] [--exe caminho] [--compare anterior.json]
#
#  As fontes sao videos da biblioteca do servidor de teste (test/appservertester/web/hls/<id>/source.mp4),
#  ditos em FONTES abaixo; a de 360p e gerada uma vez a partir da de 1080p (prepbench --reduce) e
#  fica na pasta de trabalho. Fonte que nao existe nesta maquina e pulada, com aviso.

import json, os, platform, statistics, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
LIB = os.path.join(ROOT, "test", "appservertester", "web", "hls")

# rotulo -> (arquivo, formatos). O AV1 so nas curtas: leva perto de seis vezes o tempo do video.
SOURCES = [
    ("360p 10 s",   "<reduce 3003ca0f1359a257 640 360>", ["hls", "dash-vp9", "dash-av1", "mp4-h264"]),
    ("1080p 10 s",  os.path.join(LIB, "3003ca0f1359a257", "source.mp4"), ["hls", "dash-vp9", "dash-av1", "mp4-h264"]),
    ("4K 20 s",     os.path.join(LIB, "98652b380317f30a", "source.mp4"), ["hls", "dash-vp9", "mp4-h264"]),
    ("1080p 3:51",  os.path.join(LIB, "29ae719e3df1e2bd", "source.mp4"), ["hls", "dash-vp9"]),
]

def find_exe(arg):
    if arg: return arg
    for c in (os.path.join(ROOT, "x64", "Release", "prepbench.exe"),
              os.path.expanduser("~/build/appserver-fase4/prepbench"),
              os.path.join(ROOT, "build", "prepbench")):
        if os.path.isfile(c): return c
    sys.exit("prepbench not found: build test/prepbench (Visual Studio or CMake) or pass --exe")

def machine():
    m = {"system": platform.platform(), "cpu": platform.processor() or platform.machine(), "logical_cores": os.cpu_count()}
    try:
        if os.name == "nt":
            import ctypes
            class MS(ctypes.Structure):
                _fields_ = [("l", ctypes.c_ulong), ("load", ctypes.c_ulong), ("total", ctypes.c_ulonglong), ("free", ctypes.c_ulonglong),
                            ("a", ctypes.c_ulonglong), ("b", ctypes.c_ulonglong), ("c", ctypes.c_ulonglong), ("d", ctypes.c_ulonglong), ("e", ctypes.c_ulonglong)]
            s = MS(); s.l = ctypes.sizeof(MS); ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(s))
            m["ram_gb"] = round(s.total / 2**30, 1); m["ram_free_gb"] = round(s.free / 2**30, 1)
        else:
            info = dict(l.split(":", 1) for l in open("/proc/meminfo") if ":" in l)
            m["ram_gb"] = round(int(info["MemTotal"].split()[0]) / 2**20, 1); m["ram_free_gb"] = round(int(info["MemAvailable"].split()[0]) / 2**20, 1)
    except Exception:
        pass
    return m

def run_(exe, args):
    p = subprocess.run([exe] + args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, errors="replace")
    for l in p.stdout.splitlines():
        if l.startswith("PREPBENCH "): return json.loads(l[10:])
    return {"rc": p.returncode, "error": "no result line"}

def real_source(exe, workdir, arq):
    if not arq.startswith("<reduce "): return arq
    _, sid, w, h = arq.strip("<>").split()
    de_ = os.path.join(LIB, sid, "source.mp4"); to_ = os.path.join(workdir, "fonte_%s_%sx%s.mp4" % (sid, w, h))
    if not os.path.isfile(to_) and os.path.isfile(de_):
        r = run_(exe, ["--reduce", de_, to_, w, h])
        if r.get("rc") != 0: print("  warning: did not generate the reduced source (%s)" % r)
    return to_

USAGE = """usage: prepbench.py [--repeat N] [--only "label,label"] [--formats hls,dash-vp9,...] [--exe path] [--compare previous.json]\n  without options runs the whole matrix (about 15 min with full CPU)\n  labels: %s\n  formats: hls, dash-vp9, dash-av1, mp4-h264""" % ", ".join('"%s"' % r for r, _, _ in SOURCES)

def main():
    a = sys.argv[1:]
    if "-h" in a or "--help" in a: print(USAGE); return
    def opt(name, default_value=None):
        if name in a: i = a.index(name); v = a[i + 1]; del a[i:i + 2]; return v
        return default_value
    repeats = int(opt("--repeat", "2")); only = opt("--only"); exe = find_exe(opt("--exe")); previous = opt("--compare")
    formats_list = opt("--formats")
    if a: sys.exit("unknown option: %s\n%s" % (" ".join(a), USAGE))   # nada roda por engano
    workdir = os.path.join(tempfile.gettempdir(), "prepbench_workdir"); os.makedirs(workdir, exist_ok=True)
    cases = [(r, f, [x for x in fmts if not formats_list or x in formats_list.split(",")]) for (r, f, fmts) in SOURCES if not only or r in only.split(",")]

    results = []
    start = time.time()
    for rot, arq, fmts in cases:
        arq = real_source(exe, workdir, arq)
        if not os.path.isfile(arq): print("  skipped: %s (%s does not exist on this machine)" % (rot, arq)); continue
        for fmt in fmts:
            for k in range(repeats):
                r = run_(exe, [arq, fmt, workdir]); r["label"] = rot; r["format"] = fmt; r["round"] = k + 1
                r["source_bytes"] = os.path.getsize(arq)
                results.append(r)
                print("  %-11s %-9s round %d: %s" % (rot, fmt, k + 1,
                      "%.1f s, %.2f cores, peak %.0f MB, output %.1f MB" % (r["time_s"], r["cores"], r["peak_mb"], r["output_mb"]) if r.get("rc") == 0 else "FAILED: %s" % r.get("error")), flush=True)
                if k == 0 and r.get("ladder"):   # a escada depende da fonte (bitrate, codec): fica no resultado
                    print("              source with %s kbps of video and audio %s at %s kbps; tracks (name WxH kbps): %s" % (
                          r.get("source_video_kbps"), r.get("source_audio") or "-", r.get("source_audio_kbps"), r["ladder"]), flush=True)

    # tabela: mediana, minimo e maximo por caso
    print()
    print("| Case | Source | Tracks | Preparation time | x duration | Cores | Peak memory | Output | Encoder |")
    print("|---|---|---|---|---|---|---|---|---|")
    groups = {}
    for r in results: groups.setdefault((r["label"], r["format"]), []).append(r)
    for (rot, fmt), rs in groups.items():
        ok = [r for r in rs if r.get("rc") == 0]
        if not ok: print("| %s | %s | - | failed | | | | | |" % (fmt, rot)); continue
        t = [r["time_s"] for r in ok]; m = [r["peak_mb"] for r in ok]; n = [r["cores"] for r in ok]
        r0 = ok[0]
        print("| %s | %s, %dx%d, %.1f s | %d | %.1f s (%.1f a %.1f) | %.2f | %.1f | %.0f MB (%.0f a %.0f) | %.1f MB | %s |" % (
            fmt, rot, r0["width"], r0["height"], r0["duration_s"], r0["lanes"], statistics.median(t), min(t), max(t),
            statistics.median(t) / r0["duration_s"] if r0["duration_s"] else 0, statistics.median(n),
            statistics.median(m), min(m), max(m), r0["output_mb"], (r0.get("encoder") or "").split(" | ")[0]))
    print("\n%d rounds in %.0f s" % (len(results), time.time() - start))

    os.makedirs(os.path.join(HERE, "results"), exist_ok=True)
    name = os.path.join(HERE, "results", "%s_%s.json" % (time.strftime("%Y-%m-%d_%H%M"), platform.node()))
    json.dump({"machine": machine(), "repeat": repeats, "results": results}, open(name, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
    print("result saved to", os.path.relpath(name, ROOT))

    if previous:
        before = json.load(open(previous, encoding="utf-8"))["results"]
        ga = {}
        for r in before:
            if r.get("rc") == 0: ga.setdefault((r["label"], r["format"]), []).append(r)
        print("\n| Case | Tracks before | Tracks now | Time before | Time now | Peak before | Peak now | Output before | Output now |")
        print("|---|---|---|---|---|---|---|---|---|")
        for k, rs in groups.items():
            ok = [r for r in rs if r.get("rc") == 0]
            if k in ga and ok:
                print("| %s %s | %d | %d | %.1f s | %.1f s | %.0f MB | %.0f MB | %.1f MB | %.1f MB |" % (k[1], k[0], ga[k][0]["lanes"], ok[0]["lanes"],
                      statistics.median([r["time_s"] for r in ga[k]]), statistics.median([r["time_s"] for r in ok]),
                      statistics.median([r["peak_mb"] for r in ga[k]]), statistics.median([r["peak_mb"] for r in ok]),
                      statistics.median([r["output_mb"] for r in ga[k]]), statistics.median([r["output_mb"] for r in ok])))

if __name__ == "__main__":
    main()
