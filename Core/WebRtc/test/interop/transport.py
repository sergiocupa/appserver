#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.2: DataChannel real sobre a sinalizacao da 4.1. Os 14 ecos
#  percorrem 0 a 256 KiB; o papel servidor fica sem midia por minutos.

import argparse
import json
import sys
import time
from pathlib import Path

from signaling import Bridge, server, EXE
from browser import Browser, find_browser, Failure


def run_(role, idle_ms, browser, output):
    bridge = Bridge(output / f"transport-peer-{role}.log")
    http = None
    try:
        bridge.wait_for("P")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        with Browser(browser, extras=["--allow-loopback-in-peer-connection"], url=url) as nav:
            if not nav.cdp:
                return ["browser not found"]
            nav.cdp.js(f"window.startTransport42({json.dumps(role)}, {idle_ms})", wait_for=False)
            end = time.monotonic() + idle_ms / 1000 + 75
            result = None
            while time.monotonic() < end:
                result = nav.cdp.js("window.result42")
                if result is not None:
                    break
                time.sleep(1)
            console_errors = nav.cdp.errors_list()
        events_list = bridge.events_list[:]
        (output / f"transport-{role}.json").write_text(
            json.dumps({"page": result, "http": counts, "server": events_list,
                        "console": console_errors}, ensure_ascii=False, indent=2),
            encoding="utf-8")
        errors_list = []
        if result is None:
            errors_list.append("the test did not finish in time")
        elif result.get("error"):
            errors_list.append(result["error"])
        else:
            sig = result.get("signaled", {})
            if sig.get("browserState") != "connected" or not sig.get("serverConnected"):
                errors_list.append("signaling/ICE/DTLS did not connect")
            if not result.get("opened"):
                errors_list.append("DataChannel did not open")
            if result.get("echoes") != 14 or result.get("total") != 14 or result.get("failures"):
                errors_list.append("wrong echoes: " + str(result.get("failures")))
            if result.get("afterIdle") != {"pc": "connected", "dc": "open"} or not result.get("afterIdleEcho"):
                errors_list.append("channel did not stay open/did not echo after the pause")
        if any(e["type"] == "X" for e in events_list):
            errors_list.extend(e["text"] for e in events_list if e["type"] == "X")
        errors_list.extend(console_errors)
        print(role, json.dumps(result, ensure_ascii=False), "HTTP", counts)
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
    ap.add_argument("--output", default=str(Path(__file__).resolve().parent / "results"))
    ap.add_argument("--idle-ms", type=int, default=125000)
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
            failures += [f"{role}: {e}" for e in run_(role, 0 if role == "chrome" else args.idle_ms,
                                                  args.browser, output)]
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            failures.append(f"{role}: {e}")
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
