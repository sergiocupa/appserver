"""The camera's own H.264 sent without re-encoding (RtvVideoConfig.ForwardH264), with the simulated
H.264 camera (key frame every 2 s): WebRTC and the direct session, a second viewer, and the return to
re-encoding when an AI asks for the frames.    t13_forward.py"""
import time
from common import BASE, check, direct_client, finish, http, log, browser, play, log_lines


def video(i):
    return http("GET", f"/api/realtime/state/{i}")[1].get("video", {})


def open_ids():
    return [i for i in range(1, 12) if isinstance(video(i), dict) and video(i).get("live")]


with browser() as nav:
    p = play(nav, "camera:", hold=6, close=False)
    ids = open_ids()
    v = video(ids[-1])["live"] if ids else {}
    check("1 the page plays the camera's H.264 as it is", p["framesGrew"] > 60 and v.get("forwarding") and v.get("forwarded", 0) > 60 and v.get("encoded") == 0,
          f"{p['framesGrew']} frames in 3 s; forwarded {v.get('forwarded')}, encoded {v.get('encoded')}")
    with browser() as nav2:
        q = play(nav2, "camera:", hold=8, close=True)
        check("2 a second viewer gets the picture too", q["framesGrew"] > 60, f"{q['framesGrew']} frames")
    t0 = time.time()
    http("GET", "/api/ai/frame/camera", raw=True)          # an AI asks: the frames have to be decoded
    time.sleep(4)
    v = video(ids[-1])["live"] if ids else {}
    f1 = nav.cdp.js("window.__player.stats().then(s=>s.frames)", wait_for=True)
    time.sleep(3)
    f2 = nav.cdp.js("window.__player.stats().then(s=>s.frames)", wait_for=True)
    check("3 an AI brings the re-encoding back by itself", v.get("forwarding") is False and v.get("encoded", 0) > 0, f"encoded {v.get('encoded')}")
    check("4 and the viewer keeps playing through the change", (f2 or 0) - (f1 or 0) > 60, f"{f1} -> {f2}")
    nav.cdp.js("window.__player.close()", wait_for=True)
time.sleep(8)                                              # the AI's interest expires
d = direct_client(["--api", BASE, "--url", "camera:"], 5)
check("5 the direct session sends it as it is", d.get("video", 0) > 60, str({k: v for k, v in d.items() if not k.startswith("_")})[:220])
said = [l for l in log_lines() if "own H.264" in l or "back to re-encoding" in l or "an AI wants" in l]
for l in said: log("   " + l[:150])
check("6 the log tells both changes", any("own H.264" in l for l in said) and any("an AI wants" in l for l in said))
finish()
