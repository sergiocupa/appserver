#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.8: rede ruim com o Chrome real. O proxy UDP dos testes (test_proxy_udp.c), dentro da
#  ponta C, fica entre o Chrome e a nossa conexao; so ele liga os dois. Video nos dois sentidos ao
#  mesmo tempo: o servidor manda o H.264 marcado em laco (15 quadros/s, numeros 0..59) e o Chrome
#  manda a camera falsa (numeros 0..149). Fases: 8 s limpo, 15 s com perda (1%, 5% ou 10% nos
#  dois sentidos) + 40 ms de atraso + ate 20 ms de jitter, 12 s limpo.
#
#  Confere, nos dois papeis de oferta:
#   - nenhum quadro corrompido: no Chrome e no servidor (MediaGateway) cada numero decodificado
#     anda para a frente (um quadro perdido de vez pula numeros; um quadro corrompido daria um
#     numero errado, para tras ou longe demais). No Chrome, depois de um congelamento de 1,5 s ou
#     mais, o passo tem de bater com o tempo parado (avanca_com_tempo), porque 2 s a 15 qps ja
#     passam de meio ciclo;
#   - recupera: na fase limpa do fim os dois lados voltam a 15 quadros/s, sem congelamento;
#   - a taxa se adapta e volta: a meta do Chrome (pelo TWCC que o servidor gera) e a estimativa do
#     servidor (pelo TWCC do Chrome) caem na fase ruim; nos 8 s finais cada uma fica acima da vazao
#     que o seu emissor de fato manda (a midia nao e estrangulada; o Chrome nao acusa limitacao por
#     banda). Os dois emissores sao limitados pela aplicacao (o arquivo marcado e a camera falsa
#     usam 20 a 80 kbit/s): a estimativa cai para perto da vazao medida, como no GoogCC, e nao volta
#     ao valor inicial, que nunca foi provado por trafego;
#   - pedido de quadro-chave limitado: PLI em cada sentido no maximo 1 a cada 200 ms.
#  uso: python network48.py [--loss 10,50,100] [--role chrome|server]   (perda em partes por mil)

import argparse
import json
import subprocess
import sys
import threading
import time

from signaling import EXE, ROOT
from browser import find_browser, Failure
from matrix import Session, connected_ok, RES, CAMERA, decode

CLEAN1, BAD, CLEAN2 = 8, 15, 20
TOTAL = CLEAN1 + BAD + CLEAN2


def advance(nums, cycle):
    """Passos do numero decodificado: (corrompidos, pulados). A camera do Chrome repete o 0 ao voltar."""
    corrupted, skipped_ones = [], 0
    for a, b in zip(nums, nums[1:]):
        d = (b - a) % cycle
        if d == 0 and not (a == 0 and b == 0):
            continue                                          # o mesmo quadro de novo (preparo)
        if d == 0:
            continue
        if d > cycle // 2:
            corrupted.append((a, b))
        else:
            skipped_ones += d - 1
    return corrupted, skipped_ones


GAP_MS, QPS, SLACK = 1500, 15, 2


def advance_with_time(nums, instant_ms, cycle):
    """Como o avanca(), mas depois de um buraco de BURACO_MS ou mais o passo tem de bater com o
    tempo parado (round(buraco * QPS / 1000) mod ciclo, +-FOLGA): um congelamento de 2 s a 15 qps
    pula ~30 numeros e passa de meio ciclo, o que o avanca() contaria como corrompido. Um numero
    que nao bate com o tempo continua acusado."""
    corrupted, skipped_ones = [], 0
    for (a, ta), (b, tb) in zip(zip(nums, instant_ms), zip(nums[1:], instant_ms[1:])):
        d = (b - a) % cycle
        if d == 0:
            continue
        if tb - ta >= GAP_MS:
            expected_value = round((tb - ta) * QPS / 1000) % cycle
            dif = min((d - expected_value) % cycle, (expected_value - d) % cycle)
            if dif > SLACK:
                corrupted.append((a, b))
            else:
                skipped_ones += d - 1
            continue
        if d > cycle // 2:
            corrupted.append((a, b))
        else:
            skipped_ones += d - 1
    return corrupted, skipped_ones


def rate_at(instants, from_ms, until_ms):
    k = [t for t in instants if from_ms <= t < until_ms]
    return len(k) / ((until_ms - from_ms) / 1000)


def run_(role, browser, loss, delay=40000, jitter=20000):
    s = Session(f"rede48-{loss}", role, browser, CAMERA, [("N", "0 0 0"), ("V", ""), ("U", "h264 0")], ("proxy",))
    r = None
    phases = {}
    try:
        s.js("window.midVideo46 = '0'; window.midCamera46 = " + json.dumps("1" if role == "server" else "") + ";")
        s.js(f"window.startRede48({json.dumps(role)}, {TOTAL})", wait_for=False)
        # espera o video comecar (primeiro T da ponta) e controla as fases pelo relogio daqui
        end = time.monotonic() + 30
        while time.monotonic() < end and not any(e["type"] == "T" for e in s.bridge.events_list):
            time.sleep(0.05)
        t0 = time.monotonic() - 1.0                           # o 1o T sai 1 s depois do inicio
        time.sleep(max(0, t0 + CLEAN1 - time.monotonic()))
        s.bridge.send_cmd("N", f"{loss} {delay} {jitter}")
        phases["bad"] = time.monotonic() - t0
        time.sleep(max(0, t0 + CLEAN1 + BAD - time.monotonic()))
        s.bridge.send_cmd("N", "0 0 0")
        phases["clean"] = time.monotonic() - t0
        r = s.result_("result48", TOTAL + 30)
    finally:
        console = s.close_fn()
    stats_srv = [json.loads(e["text"]) for e in s.bridge.events_list if e["type"] == "T"]
    (RES / f"rede48-{loss}-{role}.json").write_text(json.dumps({"page": r, "server": stats_srv, "phases": phases, "console": console,
                                                                 "signaling": [e for e in s.bridge.events_list if e["type"] != "T"]},
                                                                 ensure_ascii=False), encoding="utf-8")
    if r is None:
        return ["the test did not finish"], {}
    if r.get("error"):
        return [r["error"]], {}
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], {}
    errors_list, res = [], {}
    # o relogio da pagina comeca antes do video: alinha pelo primeiro quadro que chegou
    frames = r.get("frames", [])
    if not frames:
        return ["Chrome did not receive video"], {}
    base = frames[0][1]
    nums = [n for n, _ in frames]
    instant = [t - base for _, t in frames]
    corr, skip = advance_with_time(nums, instant, 60)
    res["chrome_receives"] = {"frames": len(frames), "skipped": skip, "corrupted": len(corr),
                            "qps_clean": round(rate_at(instant, 1000, CLEAN1 * 1000), 1),
                            "qps_bad": round(rate_at(instant, CLEAN1 * 1000, (CLEAN1 + BAD) * 1000), 1),
                            "qps_end": round(rate_at(instant, (TOTAL - 8) * 1000, TOTAL * 1000), 1),
                            "max_gap_end_ms": max([b - a for a, b in zip(instant, instant[1:]) if a >= (TOTAL - 8) * 1000] or [0])}
    if corr:
        errors_list.append(f"Chrome: {len(corr)} corrupted frames{corr[:5]}")
    if res["chrome_receives"]["qps_end"] < 12 or res["chrome_receives"]["max_gap_end_ms"] > 300:
        errors_list.append(f"Chrome did not return to normal at the end:{res['chrome_receives']}")
    try:
        snums, dims = decode("h264", RES / "received.264")
        sc, sp = advance(snums, 150)
        res["server_receives"] = {"frames": len(snums), "skipped": sp, "corrupted": len(sc), "resolution": dims}
        if sc:
            errors_list.append(f"server: {len(sc)} corrupted frames{sc[:5]}")
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as e:
        errors_list.append(f"decoding on the server:{e}")
    line = r.get("line", [])
    def window(field, de_, until, f):
        v = [x[field] for x in line if x.get(field) is not None and de_ <= x["t"] / 1000 - base / 1000 < until]
        return f(v) if v else None
    meta = {"before": window("out_meta", CLEAN1 - 4, CLEAN1, max), "bad_min": window("out_meta", CLEAN1, CLEAN1 + BAD, min),
            "end": window("out_meta", TOTAL - 4, TOTAL, max)}
    ours = [x["rate"] for x in stats_srv]
    res["meta_chrome_bps"] = meta
    res["server_rate_bps"] = {"before": max(ours[CLEAN1 - 4:CLEAN1] or [0]), "bad_min": min(ours[CLEAN1:CLEAN1 + BAD] or [0]),
                                "end": max(ours[TOTAL - 4:TOTAL] or [0])}
    # vazao real de cada emissor nos 8 s finais (bytes enviados)
    def throughput(series, field_t, field_b):
        k = [x for x in series if x.get(field_b) is not None and x[field_t] >= TOTAL - 8]
        return (k[-1][field_b] - k[0][field_b]) * 8 / (k[-1][field_t] - k[0][field_t]) if len(k) > 1 and k[-1][field_t] > k[0][field_t] else 0
    for i, x in enumerate(line):
        x["seg"] = x["t"] / 1000 - base / 1000
    for i, x in enumerate(stats_srv):
        x["seg"] = i + 1.0
    sent_chrome, sent_ours = throughput(line, "seg", "out_bytes"), throughput(stats_srv, "seg", "env_bytes")
    lim = [x.get("out_lim") for x in line if x["seg"] >= TOTAL - 8]
    res["throughput_end_bps"] = {"chrome": round(sent_chrome), "server": round(sent_ours), "chrome_limitation": sorted(set(map(str, lim)))}
    m_fim = window("out_meta", TOTAL - 8, TOTAL, min)
    n_end = min([x["rate"] for x in stats_srv[TOTAL - 8:TOTAL]] or [0])
    if not (meta["bad_min"] and meta["bad_min"] < meta["before"]) or not res["server_rate_bps"]["bad_min"] < res["server_rate_bps"]["before"]:
        errors_list.append(f"the rate did not adapt in the bad phase: Chrome{meta}, server{res['server_rate_bps']}")
    if not m_fim or m_fim < sent_chrome or n_end < sent_ours or any(l not in (None, "none") for l in lim):
        errors_list.append(f"the rate did not recover to cover the media: Chrome target{m_fim} x vazao {sent_chrome:.0f}, server{n_end} x {sent_ours:.0f}, limitation {set(lim)}")
    # o servidor volta a receber 15 quadros/s (timestamps RTP dos quadros nos 8 s finais)
    try:
        ts = [int(l.split(",")[1]) for l in (RES / "video_time.csv").read_text().splitlines()]
        end_ts = ts[-1]
        ult = [t for t in ts if (end_ts - t) % (1 << 32) < 8 * 90000]
        res["server_receives"]["qps_end"] = round(len(ult) / 8, 1)
        if len(ult) / 8 < 12:
            errors_list.append(f"the server did not return to 15 frames/s:{len(ult) / 8:.1f}")
    except (OSError, ValueError, IndexError) as e:
        errors_list.append(f"video times on the server:{e}")
    end_ = line[-1] if line else {}
    ult = stats_srv[-1] if stats_srv else {}
    res["pli"] = {"server_asked": end_.get("out_pli"), "chrome_asked": ult.get("plis_rx"),
                  "nack_server_asked": end_.get("out_nack"), "nack_chrome_asked": ult.get("nacks_rx"),
                  "server_retransmits": ult.get("retransmits"), "chrome_retransmits": end_.get("out_retx")}
    limit = (BAD + 5) * 5
    for who, n in (("server", end_.get("out_pli")), ("Chrome", ult.get("plis_rx"))):
        if n is not None and n > limit:
            errors_list.append(f"{who} asked for {n} key frames (limit{limit}: 1 every 200 ms)")
    if any(x.get("state") != 2 for x in stats_srv[:TOTAL - 1]) or any(x.get("state") not in (None, "connected") for x in line):
        errors_list.append("the connection left connected")
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--loss", default="10,50,100")
    ap.add_argument("--role", choices=("chrome", "server"))
    ap.add_argument("--delay", type=int, default=40000)
    ap.add_argument("--jitter", type=int, default=20000)
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    failures = []
    for loss in map(int, args.loss.split(",")):
        for role in ([args.role] if args.role else ["chrome", "server"]):
            try:
                errors_list, res = run_(role, browser, loss, args.delay, args.jitter)
            except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
                errors_list, res = [str(e)], {}
            print(f"loss {loss / 10:.0f}% {role:6} {'OK' if not errors_list else 'FAILED'} {json.dumps(res, ensure_ascii=False)}", flush=True)
            failures += [f"loss {loss}: {role}: {e}" for e in errors_list]
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
