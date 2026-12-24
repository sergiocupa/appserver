#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.4: camera Y4M falsa do Chrome para a ponta C; decode MediaGateway.

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

from signaling import Bridge, server, EXE, ROOT
from browser import Browser, find_browser, Failure

CAMERA = ROOT / "Core/WebRtc/test/data/media/camera44.y4m"
DECODER = ROOT / "x64/Release/tools/decode_video.exe"
RECEIVED = ROOT / "Core/WebRtc/test/interop/results/received.264"
NO_TWCC = False   # --no-twcc (4.11)


def run_(role, browser, output):
    bridge = Bridge(output / f"camera-peer-{role}.log")
    http = None
    result = None
    console_errors = []
    try:
        bridge.wait_for("P")
        bridge.send_cmd("U")
        bridge.wait_for("U")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        extras = ["--allow-loopback-in-peer-connection", "--use-fake-device-for-media-stream",
                  "--use-fake-ui-for-media-stream", f"--use-file-for-fake-video-capture={CAMERA}"]
        with Browser(browser, extras=extras, url=url) as nav:
            if not nav.cdp:
                return ["browser not found"]
            if NO_TWCC:
                nav.cdp.js("window.noTwcc44 = true")
            nav.cdp.js(f"window.startCamera44({json.dumps(role)})", wait_for=False)
            end = time.monotonic() + 45
            while time.monotonic() < end:
                result = nav.cdp.js("window.result44")
                if result is not None:
                    break
                time.sleep(0.5)
            console_errors = nav.cdp.errors_list()
        events_list = bridge.events_list[:]
        (output / f"camera-{role}.json").write_text(
            json.dumps({"page": result, "http": counts, "server": events_list,
                        "console": console_errors}, ensure_ascii=False, indent=2), encoding="utf-8")
    finally:
        if http:
            http.shutdown()
            http.server_close()
            thread.join(timeout=2)
        bridge.close_fn()
    errors_list = []
    if result is None:
        errors_list.append("test did not finish")
    elif result.get("error"):
        errors_list.append(result["error"])
    else:
        sig = result.get("signaled", {})
        if sig.get("browserState") != "connected" or not sig.get("serverConnected"):
            errors_list.append("ICE/DTLS did not connect")
        if NO_TWCC:
            # contraprova (4.11, A10): o transport-cc tem de ter saido da negociacao; a taxa alvo
            # e so registrada, para comparar com a rodada com TWCC
            if sig.get("twccNegotiated"):
                errors_list.append("counter-proof: TWCC was still negotiated")
        elif not sig.get("twccNegotiated"):
            errors_list.append("TWCC not negotiated")
        rate = result.get("rate", [])
        if len(rate) < 8 or rate[-1].get("framesEncoded", 0) < 70:
            errors_list.append(f"Chrome did not encode enough camera:{rate}")
        goals = [p["targetBitrate"] for p in rate if p.get("targetBitrate")]
        print(role, "TWCC" if not NO_TWCC else "NO TWCC", "Chrome target rate (bit/s):", goals, flush=True)
        # Criterio da contraprova (4.11, 16/11): sem TWCC o Chrome tambem sobe, devagar e pela perda
        # (250 -> 325 -> 352 ... 523 kbit/s em 8 s); "subiu" nao distingue. Com o feedback ele comeca
        # em 500 e chega a 600 kbit/s em 1 a 3 s; sem ele, aos 4 s ainda esta abaixo de 400 kbit/s.
        if not NO_TWCC and (len(goals) < 5 or max(goals[:5]) < 600000):
            errors_list.append(f"Chrome target rate did not reach 600 kbit/s in the first 4 seconds with TWCC:{goals}")
        if NO_TWCC and len(goals) >= 5 and max(goals[:5]) >= 600000:
            errors_list.append(f"counterproof: without TWCC Chrome reached 600 kbit/s in 4 s (the criterion does not tell them apart):{goals}")
        print(role, "Chrome outbound:", rate[-1] if rate else None)
    if not RECEIVED.is_file() or RECEIVED.stat().st_size < 1000:
        errors_list.append("no H.264 frame received")
    else:
        dec = subprocess.run([str(DECODER), str(RECEIVED)], capture_output=True,
                             text=True, cwd=str(ROOT), timeout=30)
        if dec.returncode:
            errors_list.append(f"MediaGateway decoder failed:{dec.returncode} {dec.stderr[:500]}")
        else:
            nums = [int(x.split(",")[1]) for x in dec.stdout.splitlines() if "," in x]
            if len(nums) < 60:
                errors_list.append(f"somente {len(nums)} frames decoded")
            # Chrome repete o quadro zero uma vez ao reiniciar o arquivo Y4M.
            jumps = [(a, b) for a, b in zip(nums, nums[1:])
                      if (b - a) % 150 != 1 and (a, b) != (0, 0)]
            if jumps:
                errors_list.append(f"numbers not contiguous:{jumps[:8]}")
            print(role, "MediaGateway frames:", len(nums), "first:", nums[:5], "latest:", nums[-5:])
    errors_list.extend(e["text"] for e in events_list if e["type"] == "X")
    errors_list.extend(console_errors)
    return errors_list


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--no-twcc", action="store_true", help="counterproof of 4.11: negotiates without transport-cc")
    ap.add_argument("--output", default=str(Path(__file__).resolve().parent / "results"))
    args = ap.parse_args()
    global NO_TWCC
    NO_TWCC = args.no_twcc
    if not all(p.is_file() for p in (EXE, DECODER, CAMERA)):
        print("tools/camera Y4M ausentes")
        return 1
    if not find_browser(args.browser):
        print("browser not found")
        return 77
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    failures = []
    for role in ("chrome", "server"):
        try:
            failures += [f"{role}: {e}" for e in run_(role, args.browser, output)]
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError,
                subprocess.TimeoutExpired) as e:
            failures.append(f"{role}: {e}")
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
