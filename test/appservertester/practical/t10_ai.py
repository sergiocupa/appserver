"""T11.1, T11.2: the AI entry point. The example AI (test/appservertester/ai/example_predict.py)
reads camera frames by the local route and sends results; whoever watches gets them with the video:
the page (StreamPlayer 'ai' event and the boxes drawn) and the native client (the "ai" field of the
frame object). Then a slow AI on purpose: the viewer does not slow down.
Needs a camera on the server.    t10_ai.py"""
import json, os, subprocess, sys, time
from common import BASE, BIN, HERE, check, finish, http, log, browser, play

EXAMPLE = os.path.join(HERE, "..", "ai", "example_predict.py")


def ai(seconds, delay=0):
    return subprocess.Popen([sys.executable, EXAMPLE, "--api", BASE, "--seconds", str(seconds), "--delay", str(delay)],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def stream_play(seconds):
    exe = os.path.join(BIN, "stream_play.exe" if os.name == "nt" else "stream_play")
    p = subprocess.run([exe, "--api", BASE, "--url", "camera:", "--seconds", str(seconds)], capture_output=True, text=True, timeout=seconds + 90)
    line = [l for l in p.stdout.splitlines() if l.startswith("RESULT ")]
    return json.loads(line[-1][7:]) if line else {}


c, _ = http("GET", "/api/ai/frame/camera", raw=True)
check("1 before anyone watches the camera: no frame yet (204), and the read asks for frames", c == 204, str(c))

with browser() as nav:
    p = play(nav, "camera:", hold=5, close=False)
    check("2 camera playing in the page", p["plan"] and p["framesGrew"] > 10, f"{p['framesGrew']} frames")
    c, b = http("GET", "/api/ai/frame/camera", raw=True)
    ok = c == 200 and b[:4] == b"AIF1"
    w = int.from_bytes(b[20:24], "little") if ok else 0
    h = int.from_bytes(b[24:28], "little") if ok else 0
    check("3 the AI gets a decoded frame (I420, number, capture instant)", ok and len(b) == 32 + w * h * 3 // 2, f"{w}x{h}, {len(b)} bytes")

    proc = ai(14)
    nat = stream_play(10)                       # the native viewer while the AI works
    out = proc.communicate(timeout=60)[0]
    sent = out.count("result sent")
    seen = json.loads(nav.cdp.js("JSON.stringify(window.__seen)", wait_for=False))
    log(f"   AI sent {sent} results; page ai events {seen['ai']}; native {nat}")
    check("4 the example AI sent results", sent > 10, f"{sent}")
    check("5 the page got them tied to frames (ai event) and drew the boxes", seen["ai"] > 3 and nav.cdp.js("String(!!document.querySelector('canvas'))", wait_for=False) == "true",
          f"{seen['ai']} ai events")
    check("6 the native viewer got them in the frame objects", nat.get("ai", 0) > 3, f"{nat.get('ai')} of {nat.get('objects')} objects")
    c, st = http("GET", "/api/ai/stats")
    check("7 stats: frames offered and results counted per source", c == 200 and any(s.get("results", 0) > 0 for s in st.get("sources", [])), str(st.get("sources")))

    # T11.2: a slow AI (1 s per frame): the viewer keeps its pace, results come at the AI's pace
    f1 = json.loads(nav.cdp.js("(async()=>JSON.stringify(await window.__player.stats()))()", wait_for=True))["frames"] or 0
    t1 = time.time()
    proc = ai(10, delay=1.0)
    out = proc.communicate(timeout=60)[0]
    f2 = json.loads(nav.cdp.js("(async()=>JSON.stringify(await window.__player.stats()))()", wait_for=True))["frames"] or 0
    fps = (f2 - f1) / (time.time() - t1)
    slow = out.count("result sent")
    check("8 slow AI: results only at its pace (no backlog delivered later)", 3 <= slow <= 12, f"{slow} results in 10 s")
    check("9 the viewer does not slow down", fps > 15, f"{fps:.1f} frames/s while the AI was slow")
    c, st = http("GET", "/api/ai/stats")
    cam = [s for s in st.get("sources", []) if s["source"].startswith("camera:") and s.get("offered", 0)]
    check("10 the server kept offering every frame (only the newest is read: frames between are dropped)",
          cam and cam[0]["offered"] > slow * 10, str(cam[:1]))
    nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)
finish()
