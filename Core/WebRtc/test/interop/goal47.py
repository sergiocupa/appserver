#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.7: legendas e objetos pelo DataChannel, sincronizados com o quadro (epoca, PTS e
#  numero do quadro), com o Chrome real, nos dois papeis de oferta.
#
#  A ponta C manda os 60 quadros H.264 marcados (15 quadros/s) e, antes de cada um, pelo canal:
#  o objeto do quadro (epoca, PTS = timestamp RTP do quadro pela wrtc_connection_rtp_ts, numero e
#  uma caixa); do quadro 30 em diante a epoca sobe e chega tambem um objeto atrasado da epoca
#  velha; legendas "A" (quadros 10 a 19), "B" (40 a 49) e uma "VELHA" da epoca antiga.
#  A pagina desenha caixa e legenda em cada quadro apresentado, casando pelo rtpTimestamp.
#  Confere: desvio em quadros (numero lido nas barras - numero do objeto desenhado) = 0 em todos;
#  nenhum objeto ou legenda de epoca velha desenhado; legenda so de inicio (inclusive) a fim
#  (exclusive); a caixa desenhada de fato (pixel lido de volta).

import argparse
import json
import sys
import time
from pathlib import Path

from signaling import EXE
from browser import find_browser, Failure
from matrix import Session, connected_ok, RES

EPOCH = 7


def expected_one(n):
    return "A" if 10 <= n < 20 else "B" if 40 <= n < 50 else ""


def run_(role, browser):
    s = Session("meta47", role, browser, [], [("V", ""), ("M", str(EPOCH))])
    r = None
    try:
        s.js(f"window.startMeta47({json.dumps(role)})", wait_for=False)
        r = s.result_("result47", 40)
    finally:
        console = s.close_fn()
    (RES / f"meta47-{role}.json").write_text(json.dumps({"page": r, "server": s.bridge.events_list, "console": console},
                                                          ensure_ascii=False, indent=2), encoding="utf-8")
    if r is None:
        return ["the test did not finish"], {}
    if r.get("error"):
        return [r["error"]], {}
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], {}
    errors_list = []
    qs = r.get("frames", [])
    # o quadro de preparo (o 0, mandado antes, sem metadado) nao conta
    with_pts = [q for q in qs if q["q"] is not None]
    without = [q["number"] for q in qs if q["q"] is None]
    seen_ones = {q["number"] for q in with_pts}
    deviations = [q["number"] - q["q"] for q in with_pts]
    old_ones = [q for q in qs if q["old"] or "OLD" in q["sub"]]
    wrong_captions = [(q["number"], q["sub"]) for q in with_pts if q["sub"] != expected_one(q["number"])]
    without_box = [q["number"] for q in with_pts if not q["box"]]
    summary = {"frames_presented": len(qs), "with_metadata": len(with_pts), "numbers_seen": len(seen_ones),
              "without_metadata": without, "offset_max": max(map(abs, deviations)) if deviations else None,
              "received": r.get("received"), "discarded": r.get("discarded"), "final_epoch": r.get("epoch"),
              "subtitle_A": sum(q["sub"] == "A" for q in with_pts), "subtitle_B": sum(q["sub"] == "B" for q in with_pts)}
    if len(seen_ones) < 50:
        errors_list.append(f"so {len(seen_ones)} frames with metadata presented (of 60)")
    if any(n != 0 for n in without):
        errors_list.append(f"frames without metadata (beyond preparation):{without}")
    if any(deviations):
        errors_list.append(f"deviation in frames:{sorted(set(deviations))}")
    if old_ones:
        errors_list.append(f"{len(old_ones)} frames with object or caption of an old epoch")
    if wrong_captions:
        errors_list.append(f"caption outside the interval:{wrong_captions[:8]}")
    if without_box:
        errors_list.append(f"box not drawn:{without_box[:8]}")
    # 60 objetos + 30 atrasados + 3 legendas; descartados: os 30 atrasados e a legenda velha
    if r.get("received") != 93 or r.get("discarded") != 31 or r.get("epoch") != EPOCH + 1:
        errors_list.append(f"messages: {r.get('received')} received (93), {r.get('discarded')} discarded (31), epoch {r.get('epoch')}")
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, summary


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    failures = []
    for role in ("chrome", "server"):
        try:
            errors_list, summary = run_(role, browser)
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            errors_list, summary = [str(e)], {}
        print(role, "OK" if not errors_list else "FAILED", json.dumps(summary, ensure_ascii=False))
        failures += [f"{role}: {e}" for e in errors_list]
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
