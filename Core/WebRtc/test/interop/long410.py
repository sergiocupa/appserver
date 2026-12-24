#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.10: longa duracao com o Chrome real -- 1 hora transmitindo nos dois sentidos com o
#  canal de dados ativo, sem crescimento de memoria no servidor nem deriva de sincronia.
#
#  O servidor manda video H.264 marcado e audio Opus em laco (4 s: quadros claros e bipes em 1, 2
#  e 3 s de cada volta); o Chrome manda a camera e o microfone falsos (10 s por volta: quadros
#  claros 15, 30, 45 e bipes em 1, 2, 3 s); eco pelo canal a cada segundo.
#  Confere:
#   - memoria do servidor: blocos vivos do pool do xplatbase e memoria privada do processo, media
#     dos 5 minutos finais contra a de 5 a 10 minutos (depois do aquecimento): sem crescimento
#     (blocos ate +5% +200; memoria privada ate +10% +2 MB);
#   - deriva de sincronia, media dos 5 minutos finais menos a dos 5 iniciais (depois de 1 min),
#     ate 20 ms. Servidor -> Chrome: a defasagem bipe x quadro claro de cada volta, como o Chrome
#     toca (a sincronia dele usa os nossos SR). Chrome -> servidor: a camera falsa do Chrome anda
#     a ~14,9 quadros/s (volta de 10,067 s contra 10,000 s do microfone: o conteudo deriva 67 ms
#     por volta na origem), entao a medida e a do nosso mapeamento RTP -> NTP: (chegada - captura)
#     do video menos a do audio, em janelas de 10 s, tem de ficar constante;
#   - o video nao para mais de 2 s; todos os ecos voltam; a conexao nao sai de conectada.
#  uso: python long410.py [--minutes 60] [--role chrome|server]

import argparse
import json
import statistics
import subprocess
import sys
import time

from signaling import EXE, ROOT
from browser import find_browser, Failure
from matrix import Session, connected_ok, RES, MEDIA, TOOLS_DIR

EXTRAS = ["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream",
          f"--use-file-for-fake-video-capture={MEDIA / 'camera44.y4m'}",
          f"--use-file-for-fake-audio-capture={MEDIA / 'camera45.wav'}"]


def pairs(flashes, beeps_list, window_ms):
    """Cada quadro claro com o bipe mais perto (dentro da janela): (instante, bipe - quadro)."""
    out, j = [], 0
    for f in flashes:
        while j + 1 < len(beeps_list) and abs(beeps_list[j + 1] - f) <= abs(beeps_list[j] - f):
            j += 1
        if beeps_list and abs(beeps_list[j] - f) <= window_ms:
            out.append((f, beeps_list[j] - f))
    return out


def drift(series, total_s, unit_s):
    """Media dos 5 min finais - media dos 5 min iniciais (depois de 60 s); serie = (instante, valor)."""
    ini = [v for t, v in series if 60 <= t * unit_s < 360]
    end = [v for t, v in series if t * unit_s >= total_s - 300]
    if len(ini) < 5 or len(end) < 5:
        return None, None, None
    a, b = statistics.mean(ini), statistics.mean(end)
    return round(b - a, 1), round(a, 1), round(b, 1)


def slope(pts):
    """Inclinacao de minimos quadrados de (x, y)."""
    if len(pts) < 3:
        return None
    mx = statistics.mean(x for x, _ in pts)
    my = statistics.mean(y for _, y in pts)
    den = sum((x - mx) ** 2 for x, _ in pts)
    return sum((x - mx) * (y - my) for x, y in pts) / den if den else None


def clocks(line):
    """Separa os relogios: cada inclinacao em ppm (us por segundo) contra o relogio da pagina."""
    out = {}
    def ppm(pts):
        k = slope(pts)
        return None if k is None else round(k * 1e6, 2)
    # relogio do audio da pagina (AudioContext) contra performance.now
    out["audio_page_ppm"] = ppm([(x["ctx_perf"] / 1000, x["ctx_s"] - x["ctx_perf"] / 1000) for x in line if x.get("ctx_perf")])
    # NTP dos nossos SR contra o relogio do Chrome (so quando chegou SR novo)
    for k in ("sr_a", "sr_v"):
        pts, ult = [], None
        for x in line:
            v = x.get(k)
            if v and v[0] and v[2] != ult:
                ult = v[2]
                pts.append((v[1] / 1000, (v[0] - v[1]) / 1000))
        out[k + "_ppm"] = ppm(pts)
    # buffer de jitter (media da janela de 10 s), inicio e fim, e a compensacao do NetEq
    def window(kd, kn):
        series = []
        for a, b in zip(line, line[1:]):
            if a.get(kd) is not None and b.get(kd) is not None and (b[kn] - a[kn]) > 0:
                series.append((b["t"] / 1000, (b[kd] - a[kd]) / (b[kn] - a[kn]) * 1000))
        return series
    for name, kd, kn in (("audio", "a_jb", "a_jbn"), ("video", "v_jb", "v_jbn")):
        sr = window(kd, kn)
        if len(sr) > 70:
            ini = statistics.mean(v for _, v in sr[6:36])
            end = statistics.mean(v for _, v in sr[-30:])
            out[f"jb_{name}_ms"] = [round(ini, 1), round(end, 1)]
    u = line[-1] if line else {}
    out["neteq"] = {"inserted": u.get("a_ins"), "removed": u.get("a_rem"), "hidden": u.get("a_concealed"), "total": u.get("a_total")}
    return out


def run_(role, browser, minutes):
    seconds = minutes * 60
    s = Session("longa410", role, browser, EXTRAS, [("H", ""), ("V", ""), ("U", "")])
    r = None
    try:
        s.js("window.midVideo46 = '1'; window.midCamera46 = " + json.dumps("2" if role == "server" else "") + ";")
        s.js(f"window.startLonga410({json.dumps(role)}, {seconds})", wait_for=False)
        r = s.result_("result410", seconds + 90)
    finally:
        console = s.close_fn()
    stats = [json.loads(e["text"]) for e in s.bridge.events_list if e["type"] == "T"]
    (RES / f"longa410-{role}.json").write_text(json.dumps({"page": r, "server": stats, "console": console}, ensure_ascii=False),
                                                encoding="utf-8")
    if r is None:
        return ["the test did not finish"], {}
    if r.get("error"):
        return [r["error"]], {}
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], {}
    errors_list, res = [], {}
    if len(stats) < seconds - 5:
        errors_list.append(f"the side stopped reporting after{len(stats)} s (of{seconds})")
    # ---- memoria do servidor (um T por segundo)
    def media(field, from_s, until_s):
        v = [x[field] for i, x in enumerate(stats[:seconds]) if from_s <= i < until_s and x.get(field) is not None]
        return statistics.mean(v) if v else None
    # depois do aquecimento (5 min; 1/5 da rodada nas curtas), janela de igual tamanho contra a do fim
    heat = min(300, seconds // 5)
    b0, b1 = media("blocks", heat, 2 * heat), media("blocks", seconds - heat, seconds)
    p0, p1 = media("private_kb", heat, 2 * heat), media("private_kb", seconds - heat, seconds)
    res["memory"] = {"blocks_5_10min": b0 and round(b0), "blocks_end": b1 and round(b1), "private_kb_5_10min": p0 and round(p0),
                      "private_kb_end": p1 and round(p1), "blocks_max": max((x.get("blocks", 0) for x in stats), default=None)}
    if b0 is None or b1 is None or b1 > b0 * 1.05 + 200:
        errors_list.append(f"live pool blocks grew:{res['memory']}")
    if p0 is None or p1 is None or p1 > p0 * 1.10 + 2048:
        errors_list.append(f"private memory grew:{res['memory']}")
    # ---- servidor -> Chrome: defasagem por volta
    # 8.2: o quadro claro pela chegada a trilha quando a pagina mandou (o do requestVideoFrameCallback
    # atrasa com a carga da maquina, e a carga que muda ao longo da hora virava deriva); o do rVFC fica
    # no resultado para comparar
    out_ = [(t / 1000, d) for t, d in pairs(r.get("brightsTrack") or r.get("brights", []), r.get("beeps", []), 300)]
    if r.get("brightsTrack"):
        out_rvfc = [(t / 1000, d) for t, d in pairs(r.get("brights", []), r.get("beeps", []), 300)]
        res["output_rvfc"] = dict(zip(("drift_ms", "mean_start_ms", "mean_end_ms"), drift(out_rvfc, seconds, 1)))
    dv, ini, end = drift(out_, seconds, 1)
    res["output"] = {"pairs": len(out_), "drift_ms": dv, "mean_start_ms": ini, "mean_end_ms": end,
                    "min_ms": min((d for _, d in out_), default=None), "max_ms": max((d for _, d in out_), default=None)}
    if dv is None or abs(dv) > 20:
        errors_list.append(f"drift server -> Chrome:{res['output']}")
    res["clocks"] = clocks(r.get("line", []))
    # o relogio dos nossos SR (NTP contra o relogio do Chrome) tem de andar no tempo real. O Chrome
    # nao segue uma deriva desse relogio na hora de tocar (prova por mutacao da 4.10, 16/11: o SR do
    # audio 500 ppm adiantado passou com defasagem de -1,2 ms), entao a medida dele e a que pega.
    for k in ("sr_a_ppm", "sr_v_ppm"):
        v = res["clocks"].get(k)
        if v is None or abs(v) > 50:
            errors_list.append(f"the SR clock runs off real time:{k} = {v} (limit +-50 ppm)")
    # ---- Chrome -> servidor: decodifica o que chegou
    try:
        pv = subprocess.run([str(TOOLS_DIR / "decode_video.exe"), str(RES / "received.264")], capture_output=True, text=True, timeout=600)
        pa = subprocess.run([str(TOOLS_DIR / "decode_audio.exe"), str(RES / "audio_received.opus")], capture_output=True, text=True, timeout=600)
        if pv.returncode or pa.returncode:
            raise RuntimeError(f"decoders: video{pv.returncode} audio {pa.returncode}")
        video = [tuple(map(int, x.split(","))) for x in pv.stdout.splitlines() if "," in x]
        beeps_list = [tuple(map(int, x.split(","))) for x in pa.stdout.splitlines() if "," in x]
        tv3 = [tuple(map(int, x.split(","))) for x in (RES / "video_time.csv").read_text().splitlines()]
        ta3 = [tuple(map(int, x.split(","))) for x in (RES / "audio_time.csv").read_text().splitlines()]
        tv = [x[0] for x in tv3]
        ta = [x[0] for x in ta3]
        bright_ones = sorted(tv[i] for i, n in video if n in (15, 30, 45) and tv[i] > 0)
        sounds = sorted(ta[i] + round(a * 1000000 / 48000) for i, a in beeps_list if ta[i] > 0)
        # 'claros' tem varios quadros por flash? (so os 15, 30, 45: um por flash)
        t0 = bright_ones[0] if bright_ones else 0
        ent = [((f - t0) / 1e6, d / 1000) for f, d in pairs(bright_ones, sounds, 300000)]
        # (chegada - captura NTP) por janela de 10 s, mediana; video menos audio
        def delay(t3):
            with_ = [(c, ch) for c, _, ch in t3 if c > 0]
            if not with_:
                return {}
            c0 = with_[0][1]
            jan = {}
            for c, ch in with_:
                jan.setdefault((ch - c0) // 10_000_000, []).append(ch - c)
            return {k: statistics.median(v) for k, v in jan.items()}
        av_, aa_ = delay(tv3), delay(ta3)
        dif = [(k * 10, (av_[k] - aa_[k]) / 1000) for k in sorted(set(av_) & set(aa_))]
        dv2, ini2, end2 = drift(dif, seconds, 1)
        content = drift(ent, seconds, 1)[0] if ent else None
        res["input"] = {"frames": len(video), "windows": len(dif), "mapping_drift_ms": dv2, "video_minus_audio_start_ms": ini2,
                          "video_minus_audio_end_ms": end2, "content_drift_ms": content}
        if dv2 is None or abs(dv2) > 20:
            errors_list.append(f"drift of the RTP -> NTP mapping (Chrome -> server):{res['input']}")
    except (OSError, ValueError, IndexError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(f"input: {e}")
    # ---- continuidade, canal, estado
    res["video_chrome"] = {"frames": r.get("frames"), "max_gap_ms": r.get("maxGap")}
    res["echoes"] = f"{r.get('echoes')}/{r.get('sentItems')}"
    ult = r.get("line", [])[-1] if r.get("line") else {}
    res["chrome_end"] = {k: ult.get(k) for k in ("v_dec", "v_drop", "v_lost", "v_freeze", "v_freeze_s", "a_lost", "a_concealed", "a_total", "o_enc", "heap")}
    if (r.get("maxGap") or 0) > 2000:
        errors_list.append(f"the server video stopped{r.get('maxGap')} ms in Chrome")
    if (r.get("echoes") or 0) < (r.get("sentItems") or 0) - 1:
        errors_list.append(f"channel echoes:{res['echoes']}")
    if any(x.get("state") != "connected" for x in r.get("line", [])) or any(x.get("state") != 2 for x in stats[:seconds - 1]):
        errors_list.append("the connection left connected")
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--minutes", type=int, default=60)
    ap.add_argument("--role", choices=("chrome", "server"), default="chrome")
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    try:
        errors_list, res = run_(args.role, browser, args.minutes)
    except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
        errors_list, res = [str(e)], {}
    print(f"{args.minutes} min {args.role} {'OK' if not errors_list else 'FAILED'} {json.dumps(res, ensure_ascii=False)}", flush=True)
    for e in errors_list:
        print("FAIL", e)
    return 1 if errors_list else 0


if __name__ == "__main__":
    sys.exit(main())
