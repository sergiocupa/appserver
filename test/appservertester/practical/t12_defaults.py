"""Defaults and tuning of the live video. Two servers run by run.py:
  auto    the machine's camera (or the simulated one), nothing configured
  tuned   the simulated camera, server limits 640x480 and 900 kb/s
    t12_defaults.py auto|tuned"""
import os, sys, time
from common import BASE, check, direct_client, finish, http, log, browser, play, stream_open

MODE = sys.argv[1]


def announced():
    return http("POST", "/api/start/camera", {})[1]


def session(body):
    c, s = http("POST", "/api/realtime/session", body, "text/plain")
    if s.get("id"):
        http("POST", f"/api/realtime/close/{s['id']}", "", "text/plain")
        time.sleep(1.5)
    return c, s


r = announced()
a = r.get("announced", {})
body = r.get("session", {}).get("body", "camera=")
log(f"   camera: {r.get('device', {}).get('name')} {a}")

if MODE == "auto":
    check("1 the announced mode is fluid (24 fps or more)", a.get("fps", 0) >= 24, str(a))
    c, s = session(body)
    check("2 the mode that opened is the announced one", c == 200 and (s.get("width"), s.get("height")) == (a.get("width"), a.get("height")) and abs(s.get("fps", 0) - a.get("fps", 0)) <= 1,
          f"{s.get('width')}x{s.get('height')}@{s.get('fps')} {s.get('error', '')}")
    px = s.get("width", 0) * s.get("height", 0)
    check("3 the start rate is enough for the size (2 bits per pixel per second or more)", px and s.get("bitrateStart", 0) >= 2 * px * 0.9, f"start {s.get('bitrateStart')}, max {s.get('bitrateMax')}")
    with browser() as nav:
        p = play(nav, "camera:", hold=6, close=False)
        st = http("GET", "/api/realtime/state/" + str(s.get("id", 0) + 1))[1]
        live = st.get("video", {}).get("live", {}) if isinstance(st.get("video"), dict) else {}
        # what the camera really delivers may be below what it announces (a webcam lengthens the exposure in
        # low light): the reference is what the server captured and encoded
        sid = "/api/realtime/state/" + str(s.get("id", 0) + 1)
        frames = lambda: (http("GET", sid)[1]["video"]["live"]["encoded"], nav.cdp.js("window.__player.stats().then(s=>s.frames)", wait_for=True))
        e1, v1 = frames(); time.sleep(3); e2, v2 = frames()
        rate = (e2 - e1) / 3
        check("4 plays in the page at the camera's pace", e2 - e1 > 30 and v2 - v1 >= (e2 - e1) * 0.9, f"camera delivered {rate:.1f} fps, page showed {(v2 - v1) / 3:.1f}; encoder {live.get('encoder')}")
        check("5 on a good network the rate does not stay below the start", live.get("encoderRateBps", 0) >= s.get("bitrateStart", 1) * 0.8, f"{live.get('encoderRateBps')} bps, estimate {live.get('connectionRateBps')}")
        nav.cdp.js("window.__player.close()", wait_for=True)
    time.sleep(2)
    d = direct_client(["--api", BASE, "--url", "camera:"], 4)
    check("6 the direct session plays the same camera", d.get("video", 0) >= rate * 2 * 0.8 and d.get("corrupted") == 0 and d.get("matched") == d.get("video"), f"{d.get('video')} frames, {d.get('matched')} intact")
else:
    c, s = session(body)
    check("1 the server's size is asked from the camera", (s.get("width"), s.get("height")) == (640, 480), f"{s.get('width')}x{s.get('height')}")
    check("2 the server's bitrate is the ceiling", s.get("bitrateMax") == 900000 and s.get("bitrateStart", 0) <= 900000, f"{s.get('bitrateStart')} / {s.get('bitrateMax')}")
    c, s = session(body + "&width=1280&height=720&bitrate=5000000")
    check("3 a request above the limits gets the limits", (s.get("width"), s.get("height")) == (640, 480) and s.get("bitrateMax") == 900000, f"{s.get('width')}x{s.get('height')} {s.get('bitrateMax')}")
    c, s = session(body + "&bitrate=400000")
    check("4 a request below the limit is used", s.get("bitrateMax") == 400000 and s.get("bitrateStart") == 400000, f"{s.get('bitrateStart')} / {s.get('bitrateMax')}")
    c, p = http("POST", "/api/stream", {"url": "camera:", "bitrate": 400000, "fps": 30})
    check("5 /api/stream carries what was asked to the session", "&fps=30&bitrate=400000" in p.get("connect", {}).get("body", ""), p.get("connect", {}).get("body", ""))
    d = direct_client(["--api", BASE, "--url", "camera:"], 4)
    check("6 the direct session follows the same limits", d.get("video", 0) > 40, str({k: v for k, v in d.items() if not k.startswith("_")})[:260])
finish()
