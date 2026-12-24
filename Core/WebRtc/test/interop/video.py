#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.3: H.264 marcado do servidor para o Chrome real.

import argparse
import json
import sys
import time
from pathlib import Path

from signaling import Bridge, server, EXE
from browser import Browser, find_browser, Failure


def run_(role, browser, output, codec):
    bridge = Bridge(output / f"video-peer-{codec}-{role}.log")
    http = None
    try:
        bridge.wait_for("P")
        bridge.send_cmd("V", "" if codec == "h264" else codec)
        bridge.wait_for("V")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        with Browser(browser, extras=["--allow-loopback-in-peer-connection"], url=url) as nav:
            if not nav.cdp:
                return ["browser not found"]
            nav.cdp.js(f"window.startVideo43({json.dumps(role)})", wait_for=False)
            end = time.monotonic() + 45
            result = None
            while time.monotonic() < end:
                result = nav.cdp.js("window.result43")
                if result is not None:
                    break
                time.sleep(0.5)
            console_errors = nav.cdp.errors_list()
        events_list = bridge.events_list[:]
        (output / f"video-{codec}-{role}.json").write_text(
            json.dumps({"page": result, "http": counts, "server": events_list,
                        "console": console_errors}, ensure_ascii=False, indent=2),
            encoding="utf-8")
        errors_list = []
        if result is None:
            errors_list.append("the test did not finish")
        elif result.get("error"):
            errors_list.append(result["error"])
        else:
            sig = result.get("signaled", {})
            if sig.get("browserState") != "connected" or not sig.get("serverConnected"):
                errors_list.append("ICE/DTLS did not connect")
            frames = result.get("frames", [])
            nums = [f["number"] for f in frames]
            stats0 = (result.get("stats") or [{}])[0]
            delivered = stats0.get("framesDecoded", 0) >= 60 and stats0.get("framesDropped", 1) == 0
            # 8.7: o leitor da pagina (MediaStreamTrackProcessor, mesmo com fila de 120) perde as vezes
            # quadros que o Chrome decodificou -- medido em 12 rodadas: 2 a 5 por rodada em 4 delas,
            # com o getStats dizendo 61 decodificados e 0 descartados. A entrega e a do getStats; a
            # sequencia lida tem de ir do 0 ao 59 so para frente, e so com a entrega confirmada aceita
            # ate 6 (10%) que o leitor nao viu.
            remaining = sorted(set(range(60)) - set(nums))
            in_order = all(b > a for a, b in zip(nums, nums[1:])) and all(0 <= n < 60 for n in nums)
            if not nums or nums[0] != 0 or nums[-1] != 59 or not in_order or (remaining and not delivered) or len(remaining) > 6:
                errors_list.append(f"sequencia visivel incorreta: {nums}")
            elif remaining:
                print(role, "the page reader did not see", remaining, "(Chrome decoded all)")
            if result.get("videoWidth") != 320 or result.get("videoHeight") != 180:
                errors_list.append("wrong resolution")
            if frames:
                duration = (frames[-1]["now"] - frames[0]["now"]) / 1000
                fps = (len(frames) - 1) / duration if duration else 0
                expected = 15 if codec == "h264" else 10
                if not expected * 0.8 <= fps <= expected * 1.2:
                    errors_list.append(f"fps outside the range:{fps:.2f}")
            stats = result.get("stats", [])
            if (len(stats) != 1 or stats[0].get("framesDecoded", 0) < 60
                    or stats[0].get("framesDropped", 0) != 0
                    or stats[0].get("framesReceived", 0) < 60):
                errors_list.append(f"getStats does not confirm the decoding:{stats}")
            print(role, "frames", len(frames), "stats", stats)
        if counts.get("/go") != 1 or not any(e["type"] == "D" and e["text"] == "60" for e in events_list):
            errors_list.append("server did not send the 60 frames")
        errors_list.extend(e["text"] for e in events_list if e["type"] == "X")
        errors_list.extend(console_errors)
        return errors_list
    finally:
        if http:
            http.shutdown()
            http.server_close()
            thread.join(timeout=2)
        bridge.close_fn()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--codec", choices=("h264", "vp8", "vp9", "av1", "h265"), default="h264")
    ap.add_argument("--output", default=str(Path(__file__).resolve().parent / "results"))
    args = ap.parse_args()
    if not EXE.is_file():
        print("signaling.exe missing; build the tools")
        return 1
    if not find_browser(args.browser):
        print("browser not found")
        return 77
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    failures = []
    for role in ("chrome", "server"):
        try:
            failures += [f"{role}: {e}" for e in run_(role, args.browser, output, args.codec)]
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            failures.append(f"{role}: {e}")
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
