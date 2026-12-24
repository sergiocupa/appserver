"""T10.1, T10.2, T10.3: self-recovery, with faults injected by the test hooks (server started with
APPSERVER_TEST_HOOKS=1, run.py does it): camera without frames, encoder failing, a session
created and never connected. Needs a camera on the server.
    t9_recover.py"""
import json, time
from common import check, finish, http, log, log_lines, realtime_sessions, wait, browser, play

def fault(name, secs): return http("POST", f"/api/health/fault/{name}/{secs}", "")[0]

with browser() as nav:
    # T10.1: the camera stops for 6 s: recovering, then the video comes back
    p = play(nav, "camera:", hold=3, close=False)
    check("1 camera playing before the fault", p["plan"] and p["framesGrew"] > 10, f"{p['framesGrew']} frames")
    fault("camera-stall", 6)
    time.sleep(12)
    seen = json.loads(nav.cdp.js("(async()=>JSON.stringify({s: await window.__player.stats()}))()", wait_for=True))
    f1 = seen["s"]["frames"] or 0
    time.sleep(3)
    f2 = json.loads(nav.cdp.js("(async()=>JSON.stringify(await window.__player.stats()))()", wait_for=True))["frames"] or 0
    lines = log_lines()
    check("2 the log shows the stall and the reopening", any("reopening the camera" in l or "camera without frames" in l for l in lines)
          and any("camera reopened" in l for l in lines))
    check("3 the video comes back after the camera returns", f2 - f1 > 20, f"{f2 - f1} frames in 3 s")
    nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)

    # T10.1 limit: the camera does not come back: the session ends with the reason, the page says failed
    p = play(nav, "camera:", hold=2, close=False)
    fault("camera-stall", 90)
    gave_up = wait(lambda: [l for l in log_lines("warn") if "did not come back after 6 attempts" in l], 90, 2)
    seen = json.loads(nav.cdp.js("JSON.stringify(window.__seen)", wait_for=False))
    check("4 without the camera up to the limit: the log shows the attempts and the end of the session", bool(gave_up), gave_up[-1] if gave_up else "")
    check("5 the page was told: recovering with the server's reason", any(seen.get("recovering", [])), str(seen.get("recovering", [])[:3]))
    nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)
    http("POST", "/api/health/fault/camera-stall/0", "")
    time.sleep(1)

    # T10.2: the encoder fails 30 times in a row: software, the session goes on
    p = play(nav, "camera:", hold=2, close=False)
    fault("encoder-fail", 3)
    time.sleep(8)
    f1 = json.loads(nav.cdp.js("(async()=>JSON.stringify(await window.__player.stats()))()", wait_for=True))["frames"] or 0
    time.sleep(3)
    f2 = json.loads(nav.cdp.js("(async()=>JSON.stringify(await window.__player.stats()))()", wait_for=True))["frames"] or 0
    lines = log_lines()
    check("6 encoder failing: moved to the software encoder (log)", any("moving to the software encoder" in l for l in lines))
    check("7 ... without dropping the session: video keeps arriving", f2 - f1 > 60 and (realtime_sessions() or 0) >= 1, f"{f2 - f1} frames in 3 s")
    nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)

# T10.3: a session created and never connected is released and logged as an orphan (after 2 min)
c, cam = http("POST", "/api/start/camera", "{}")
c, s = http("POST", "/api/realtime/session", cam.get("session", {}).get("body", "camera="), "text/plain")
log(f"   orphan session {s.get('id')} created; waiting for the release (2 min)")
gone = wait(lambda: any("orphan session released" in l for l in log_lines("warn")), 170, 5)
check("8 the orphan is released and registered", gone and realtime_sessions() == 0, f"sessions {realtime_sessions()}")
bal = [l for l in log_lines() if "orphan (never connected" in l]
check("9 its balance leaves nothing held", bal and "0 device(s)" in bal[-1], bal[-1] if bal else "")
c, cam = http("POST", "/api/start/camera", "{}")
check("10 the camera is free again", cam.get("state") == "ready", cam.get("message"))
finish()
