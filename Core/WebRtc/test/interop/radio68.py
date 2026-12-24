#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 6.8: o WebRTC completo com o Chrome real em cada perfil de rede de radio
#  (test/radio_profiles.h), pelo proxy UDP dentro da ponta C, com a nossa conexao nos prazos de
#  radio (argumento "radio" da ponta: ICE e SCTP). Video nos dois sentidos como na 4.8 (o servidor
#  manda o H.264 marcado em laco a 15 quadros/s; o Chrome manda a camera falsa). Fases: 8 s limpo,
#  o perfil (comando K), 20 s limpo. Fica de fora o perfil "quedas" (quedas de 15 e 40 s): o Chrome
#  fecha a conexao depois de 30 s sem consentimento, qualquer que seja o nosso prazo.
#
#  Confere em cada perfil:
#   - nenhum quadro corrompido, no Chrome e no servidor (numeros decodificados so andam para frente;
#     no Chrome, depois de um buraco de 2 s ou mais o numero nao diz nada: o ciclo do video marcado
#     e de 60 quadros, 4 s a 15 quadros/s, e uma queda de 4 s leva quase um ciclo inteiro);
#   - a conexao nunca FALHA (pode ficar "disconnected" numa queda) e esta conectada ate o teste
#     fechar (a ultima linha de cada lado ja e do fechamento: "closed" e o estado 5);
#   - recupera: nos 8 s finais (limpos) o Chrome volta a 15 quadros/s, sem buraco > 300 ms;
#   - nos perfis com banda estreita (banda, radio, minima), a meta do Chrome e a nossa estimativa
#     caem durante o perfil.
#  Mede: quadros/s durante o perfil, PLI e NACK de cada lado, taxas antes/durante/fim.
#  uso: python radio68.py [--profiles quedas_curtas,rajadas,banda,rtt,radio,minima] [--role chrome|server]

import argparse
import json
import subprocess
import sys
import time

from signaling import EXE
from browser import find_browser, Failure
from matrix import Session, connected_ok, RES, CAMERA, decode
from network48 import advance, rate_at

DURATION = {"short_drops": 26, "bursts": 30, "bandwidth": 40, "rtt": 40, "radio": 35, "minimum": 30}
NARROW = ("bandwidth", "radio", "minimum")
CLEAN1, CLEAN2 = 8, 20
CYCLE, QPS = 60, 15


def advance_with_time(nums, instant_ms):
    """Como o avanca(), mas o passo depois de um buraco >= meio ciclo (2 s) nao e conferido: a
    queda pode ter levado quase um ciclo inteiro, e o numero mod 60 parece andar para tras."""
    corrupted, skipped_ones = [], 0
    for (a, ta), (b, tb) in zip(zip(nums, instant_ms), zip(nums[1:], instant_ms[1:])):
        d = (b - a) % CYCLE
        if d == 0:
            continue
        if tb - ta >= (CYCLE // 2) * 1000 / QPS:
            skipped_ones += max(0, round((tb - ta) * QPS / 1000) - 1)
            continue
        if d > CYCLE // 2:
            corrupted.append((a, b))
        else:
            skipped_ones += d - 1
    return corrupted, skipped_ones


def run_(profile, role, browser):
    d = DURATION[profile]
    total = CLEAN1 + d + CLEAN2
    s = Session(f"radio68-{profile}", role, browser, CAMERA, [("N", "0 0 0"), ("V", ""), ("U", "h264 0")], ("proxy", "radio"))
    r = None
    try:
        s.js("window.midVideo46 = '0'; window.midCamera46 = " + json.dumps("1" if role == "server" else "") + ";")
        s.js(f"window.startRede48({json.dumps(role)}, {total})", wait_for=False)
        end = time.monotonic() + 30
        while time.monotonic() < end and not any(e["type"] == "T" for e in s.bridge.events_list):
            time.sleep(0.05)
        t0 = time.monotonic() - 1.0
        time.sleep(max(0, t0 + CLEAN1 - time.monotonic()))
        s.bridge.send_cmd("K", profile)
        time.sleep(max(0, t0 + CLEAN1 + d - time.monotonic()))
        s.bridge.send_cmd("N", "0 0 0")
        r = s.result_("result48", total + 30)
    finally:
        console = s.close_fn()
    stats_srv = [json.loads(e["text"]) for e in s.bridge.events_list if e["type"] == "T"]
    (RES / f"radio68-{profile}-{role}.json").write_text(json.dumps({"page": r, "server": stats_srv, "console": console,
                                                                    "signaling": [e for e in s.bridge.events_list if e["type"] != "T"]},
                                                                   ensure_ascii=False), encoding="utf-8")
    if r is None:
        return ["the test did not finish"], {}
    if r.get("error"):
        return [r["error"]], {}
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], {}
    errors_list, res = [], {}
    frames = r.get("frames", [])
    if not frames:
        return ["Chrome did not receive video"], {}
    base = frames[0][1]
    nums = [n for n, _ in frames]
    instant = [t - base for _, t in frames]
    corr, skip = advance_with_time(nums, instant)
    res["chrome_receives"] = {"frames": len(frames), "skipped": skip, "corrupted": len(corr),
                            "qps_before": round(rate_at(instant, 1000, CLEAN1 * 1000), 1),
                            "qps_profile": round(rate_at(instant, CLEAN1 * 1000, (CLEAN1 + d) * 1000), 1),
                            "qps_end": round(rate_at(instant, (total - 8) * 1000, total * 1000), 1),
                            "max_gap_end_ms": max([b - a for a, b in zip(instant, instant[1:]) if a >= (total - 8) * 1000] or [0])}
    if corr:
        errors_list.append(f"Chrome: {len(corr)} corrupted frames{corr[:5]}")
    if res["chrome_receives"]["qps_end"] < 12 or res["chrome_receives"]["max_gap_end_ms"] > 300:
        errors_list.append(f"Chrome did not return to normal at the end:{res['chrome_receives']}")
    try:
        snums, dims = decode("h264", RES / "received.264")
        sc, sp = advance(snums, 150)
        res["server_receives"] = {"frames": len(snums), "skipped": sp, "corrupted": len(sc)}
        if sc:
            errors_list.append(f"server: {len(sc)} corrupted frames{sc[:5]}")
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(f"decoding on the server:{e}")
    line = r.get("line", [])
    for x in line:
        x["seg"] = x["t"] / 1000 - base / 1000

    def window(field, de_, until, f):
        v = [x[field] for x in line if x.get(field) is not None and de_ <= x["seg"] < until]
        return f(v) if v else None
    meta = {"before": window("out_meta", CLEAN1 - 4, CLEAN1, max), "profile_min": window("out_meta", CLEAN1, CLEAN1 + d, min),
            "end": window("out_meta", total - 4, total, max)}
    ours = [x["rate"] for x in stats_srv]
    res["meta_chrome_bps"] = meta
    res["server_rate_bps"] = {"before": max(ours[CLEAN1 - 4:CLEAN1] or [0]), "profile_min": min(ours[CLEAN1:CLEAN1 + d] or [0]),
                                "end": max(ours[total - 4:total] or [0])}
    if profile in NARROW:
        if not (meta["profile_min"] and meta["before"] and meta["profile_min"] < meta["before"]):
            errors_list.append(f"Chrome's target did not drop with the narrow bandwidth:{meta}")
        if not res["server_rate_bps"]["profile_min"] < res["server_rate_bps"]["before"]:
            errors_list.append(f"our estimate did not drop with the narrow bandwidth:{res['server_rate_bps']}")
    states = sorted(set(str(x.get("state")) for x in line))
    res["chrome_states"] = states
    before_close = [x for x in line if x.get("state") != "closed"]
    if "failed" in states or (before_close and before_close[-1].get("state") not in (None, "connected")):
        errors_list.append(f"the Chrome connection failed or was not connected on close:{states}")
    our_ones = [x.get("state") for x in stats_srv]
    ours_before = [e for e in our_ones if e != 5]
    res["server_states"] = sorted(set(our_ones))
    if 4 in our_ones or (ours_before and ours_before[-1] != 2):
        errors_list.append(f"our connection failed or was not connected on close:{sorted(set(our_ones))}")
    end_ = line[-1] if line else {}
    ult = stats_srv[-1] if stats_srv else {}
    res["pli"] = {"server_asked": end_.get("out_pli"), "chrome_asked": ult.get("plis_rx"),
                  "nack_server_asked": end_.get("out_nack"), "nack_chrome_asked": ult.get("nacks_rx")}
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--profiles", default=",".join(DURATION))
    ap.add_argument("--role", choices=("chrome", "server"), default="chrome")
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    failures = []
    for profile in args.profiles.split(","):
        try:
            errors_list, res = run_(profile, args.role, browser)
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            errors_list, res = [str(e)], {}
        print(f"{profile:14} {args.role:6} {'OK' if not errors_list else 'FAILED'} {json.dumps(res, ensure_ascii=False)}", flush=True)
        failures += [f"{profile}: {e}" for e in errors_list]
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
