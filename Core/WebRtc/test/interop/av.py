#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.5: áudio Opus e vídeo H.264 com pulsos alinhados.

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

from signaling import Bridge, server, EXE, ROOT
from browser import Browser, find_browser, Failure
from matrix import source_deviations, shown_deviations, wraps, VIDEO_AV, measure_zero, check_clock


def run_output(role, browser, output):
    """Repete uma vez se a saida de audio do Chrome travou (buffer de audio muito acima do alvo)."""
    errors_list, st = run_one_output(role, browser, output)
    if errors_list and st.get("jb") and st.get("jbt") is not None and st["jb"] > st["jbt"] + 30:
        print(role, f"Chrome audio output stalled (buffer{st['jb']:.0f} ms, target {st['jbt']:.0f} ms); repeated")
        errors_list, st = run_one_output(role, browser, output)
    return errors_list


def run_one_output(role, browser, output):
    bridge = Bridge(output / f"av-peer-{role}.log")
    http = None
    try:
        bridge.wait_for("P")
        bridge.send_cmd("H")
        bridge.wait_for("H")
        bridge.send_cmd("V", VIDEO_AV)
        bridge.wait_for("V")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        extras = ["--allow-loopback-in-peer-connection", "--autoplay-policy=no-user-gesture-required"]
        with Browser(browser, extras=extras, url=url) as nav:
            if not nav.cdp:
                return ["browser not found"]
            nav.cdp.js(f"window.startAV45({json.dumps(role)})", wait_for=False)
            end = time.monotonic() + 50
            result = None
            while time.monotonic() < end:
                result = nav.cdp.js("window.result45")
                if result is not None:
                    break
                time.sleep(0.5)
            # 8.1: o zero da medida, no mesmo navegador e na mesma taxa (o proprio Chrome mandando)
            if result is not None and not result.get("error"):
                result["zero_ms"], result["zero_offsets_ms"], _ = measure_zero(nav.cdp.js)
            console = nav.cdp.errors_list()
        (output / f"av-{role}.json").write_text(json.dumps(
            {"page": result, "http": counts, "server": bridge.events_list,
             "console": console}, ensure_ascii=False, indent=2), encoding="utf-8")
        if result is None:
            return ["test did not finish"], {}
        if result.get("error"):
            return [result["error"]], {}
        st = (result.get("stats") or [{}])[0]
        beeps = result.get("beeps", [])
        flashes = result.get("flashes", [])
        print(role, "beeps", beeps, "flashes", flashes)
        errors = []
        if len(beeps) != 9 or len(flashes) != 9:
            errors.append(f"9 beeps/flashes expected (three laps): {len(beeps)}/{len(flashes)}")
        else:
            # a terceira volta: nas primeiras o Chrome ainda acerta a sincronia pelos nossos SR.
            # Medida como se ve e ouve (exibicao do quadro, saida do audio): matriz.desvios_exibidos
            raw_values = shown_deviations(result)[6:]
            if None in raw_values:
                errors.append(f"no display instant for some bright frame:{raw_values}")
                raw_values = [0 if x is None else x for x in raw_values]
            # 8.1: so informacao: a medida pela saida de audio e pela exibicao, e ela menos o zero
            z = result.get("zero_ms")
            print(role, "info: measurement ms", raw_values, "zero", z,
                  "measurement minus zero", None if z is None else [round(x - z, 1) for x in raw_values])
        # 8.1: a prova: o relogio que o servidor anuncia, como o Chrome o le e sincroniza
        e_rel, info = check_clock(result, bridge.events_list, 48000)
        print(role, "clock", info)
        errors += e_rel
        errors += [e["text"] for e in bridge.events_list if e["type"] == "X"]
        errors += console
        return errors, st
    finally:
        if http:
            http.shutdown()
            http.server_close()
            thread.join(timeout=2)
        bridge.close_fn()


def run_input(role, browser, output):
    bridge = Bridge(output / f"av-input-peer-{role}.log")
    http = None
    result = None
    console = []
    try:
        bridge.wait_for("P")
        bridge.send_cmd("H")
        bridge.wait_for("H")
        bridge.send_cmd("U")
        bridge.wait_for("U")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        extras = ["--allow-loopback-in-peer-connection", "--use-fake-device-for-media-stream",
                  "--use-fake-ui-for-media-stream",
                  f"--use-file-for-fake-video-capture={ROOT / 'Core/WebRtc/test/data/media/camera44.y4m'}",
                  f"--use-file-for-fake-audio-capture={ROOT / 'Core/WebRtc/test/data/media/camera45.wav'}"]
        with Browser(browser, extras=extras, url=url) as nav:
            if not nav.cdp:
                raise RuntimeError("browser not found")
            nav.cdp.js("window.measure46 = true;")
            nav.cdp.js(f"window.startAVInput45({json.dumps(role)})", wait_for=False)
            end = time.monotonic() + 35
            result = None
            while time.monotonic() < end:
                result = nav.cdp.js("window.result45Input")
                if result is not None:
                    break
                time.sleep(0.5)
            console = nav.cdp.errors_list()
        (output / f"av-input-{role}.json").write_text(json.dumps(
            {"page": result, "http": counts, "server": bridge.events_list,
             "console": console}, ensure_ascii=False, indent=2), encoding="utf-8")
    finally:
        if http:
            http.shutdown()
            http.server_close()
            thread.join(timeout=2)
        bridge.close_fn()
    errors = []
    if not result:
        errors.append("test did not finish")
    elif result.get("error"):
        errors.append(result["error"])
    else:
        sig = result.get("signaled", {})
        if sig.get("browserState") != "connected" or not sig.get("serverConnected"):
            errors.append("ICE/DTLS did not connect")
        kinds = {x["kind"]: x for x in result.get("stats", [])}
        if kinds.get("audio", {}).get("packetsSent", 0) < 600 or kinds.get("video", {}).get("framesEncoded", 0) < 200:
            errors.append(f"Chrome did not send enough audio/video:{kinds}")
    tools = ROOT / "x64/Release/tools"
    captured = ROOT / "Core/WebRtc/test/interop/results"
    def decoded(name, path):
        p = subprocess.run([str(tools / name), str(captured / path)], capture_output=True,
                           text=True, timeout=30)
        if p.returncode:
            raise RuntimeError(f"{name}: code {p.returncode}: {p.stderr[:200]}")
        return [tuple(map(int, x.split(","))) for x in p.stdout.splitlines()]
    try:
        video = decoded("decode_video.exe", "received.264")
        audio = decoded("decode_audio.exe", "audio_received.opus")
        tv = [tuple(map(int, x.split(","))) for x in (captured / "video_time.csv").read_text().splitlines()]
        ta = [tuple(map(int, x.split(","))) for x in (captured / "audio_time.csv").read_text().splitlines()]
        numbers = [n for _, n in video]
        jumps = [(a, b) for a, b in zip(numbers, numbers[1:])
                  if (b - a) % 150 != 1 and (a, b) != (0, 0)]
        if jumps:
            errors.append(f"received frames not contiguous:{jumps[:5]}")
        vol = wraps(video)
        flashes = [((vol[i], n), tv[i][0]) for i, n in video if n in (15, 30, 45) and tv[i][0] > 0]
        beeps_list = [(i, ta[i][0] + round(am * 1000000 / 48000))
                 for i, am in audio if ta[i][0] > 0]
        if len(flashes) < 3 or len(beeps_list) < 3:
            errors.append(f"few A/V events with SR:{flashes} / {beeps_list}")
        else:
            # A segunda volta do arquivo ocorre depois de ambos os SRs.
            flashes = flashes[-3:]
            beeps_list = beeps_list[-3:]
            deviations = [round((b[1] - v[1]) / 1000, 1) for v, b in zip(flashes, beeps_list)]
            # a camera e o microfone falsos do Chrome tem voltas de duracoes diferentes
            # (10,066 x 10,000 s): a defasagem ja muda na origem. Conta o que o caminho acrescenta.
            source = source_deviations((result or {}).get("source"), [v[0] for v in flashes])
            print("input", role, "frames", len(video), "beeps", len(audio),
                  "defasagem ms", deviations, "origin ms", source and [None if x is None else round(x, 1) for x in source])
            if not source or None in source:
                errors.append(f"no source offset to compare against:{source}")
            else:
                increment = [round(d - f, 1) for d, f in zip(deviations, source)]
                print("input", role, "acrescimo ms", increment)
                if any(abs(x) > 40 for x in increment):
                    errors.append(f"the path changed the A/V offset by more than 40 ms:{increment}")
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
        errors.append(str(exc))
    errors.extend(console)
    return errors


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--output", default=str(Path(__file__).resolve().parent / "results"))
    ap.add_argument("--input", action="store_true")
    args = ap.parse_args()
    if not EXE.is_file():
        return 1
    if not find_browser(args.browser):
        return 77
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    failures = []
    for role in ("chrome", "server"):
        try:
            runner = run_input if args.input else run_output
            failures += [f"{role}: {e}" for e in runner(role, args.browser, output)]
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            failures.append(f"{role}: {e}")
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
