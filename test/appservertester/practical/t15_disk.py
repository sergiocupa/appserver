"""Disk of the server: the temporary a crash leaves, the disk nearly full (test hook "disk-full") and
the library's size limit. Started by run.py twice:
    t15_disk.py full <temp folder> <a.mp4> [a.mp4 as the server sees it]   hooks on, its own TempDir
    t15_disk.py limit <library folder>         server with "libraryMaxMB": 1 and an old library"""
import json, os, sys, time
from common import BASE, browser, check, finish, http, log, play, stream_open, upload, wait

MODE = sys.argv[1]


def disk():
    return http("GET", "/api/media/disk")[1]


if MODE == "full":
    temp, media = sys.argv[2], sys.argv[3]
    server_media = sys.argv[4] if len(sys.argv) > 4 else media   # the Linux server in WSL sees /mnt/...
    left = [f for f in os.listdir(temp) if f.startswith("appsrv_") and f.endswith(".body")]
    check("1 the temporary left by a stopped server was removed at the start", "appsrv_2147480000_3.body" not in left, str(left))
    log_lines = http("GET", "/api/health/log/info")[1].get("lines", [])
    check("2 the log says it", any("left by a stopped server" in l for l in log_lines))
    d = disk()
    check("3 /api/media/disk: state, free space and the default minimum", d.get("state") == "ok" and d.get("freeBytes", 0) > 0 and d.get("minFreeBytes") == 1024 * 1024 * 1024,
          f"{d.get('state')} free {d.get('freeBytes', 0) // 2**20} MB, minimum {d.get('minFreeBytes', 0) // 2**20} MB")
    h = http("GET", "/api/health")[1].get("disk", {})
    check("4 /api/health shows the disk of the pages and of the temporaries", h.get("web", {}).get("freeBytes", 0) > 0 and h.get("temp", {}).get("freeBytes", 0) > 0, str(h))

    with browser() as nav:
        # a recording of the browser's camera in progress when the disk fills up
        o = play(nav, "browser:", 4, {"record": True}, close=False)
        sid = nav.cdp.js("window.__player && window.__player._session ? String(window.__player._session.id) : ''")
        st = http("GET", f"/api/realtime/state/{sid}")[1] if sid else {}
        check("5 a recording of the browser's camera is running", st.get("recording", {}).get("name"), f"session {sid}: {st.get('recording')}")
        http("POST", "/api/health/fault/disk-full/40", "")
        st = wait(lambda: (lambda s: s if s.get("recording", {}).get("closedBy") else None)(http("GET", f"/api/realtime/state/{sid}")[1]), 10) or {}
        check("6 disk nearly full: the recording closes and the session goes on", st.get("recording", {}).get("closedBy") == "disk-full" and st.get("state") is not None,
              f"{st.get('recording')} state {st.get('state')}")
        name = st.get("recording", {}).get("name", "")
        nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)
    c, r = upload(media)
    check("7 an upload is refused with the next action", c == 507 and r.get("state") == "no-space" and r.get("next") == "free-space", f"{c} {r.get('state')} {r.get('message')}")
    c, p = stream_open("file:" + server_media.replace("\\", "/"))
    check("8 a file by its path too", c == 507 and p.get("state") == "no-space", f"{c} {p.get('state')}")
    c, s = http("POST", "/api/realtime/session", "record=other&receive=0", "text/plain")
    check("9 a new recording too", c == 507 and "almost full" in s.get("error", ""), f"{c} {s.get('error')}")
    d = wait(lambda: (lambda x: x if x.get("state") == "critical" else None)(disk()), 8) or disk()
    check("10 /api/media/disk says critical", d.get("state") == "critical", d.get("state"))
    log_lines = http("GET", "/api/health/log/warn")[1].get("lines", [])
    check("11 the log says why", any("recording" in l and "disk is nearly full" in l for l in log_lines))
    http("POST", "/api/health/fault/disk-full/0", "")
    d = wait(lambda: (lambda x: x if x.get("state") == "ok" else None)(disk()), 10) or {}
    c, r = upload(media)
    check("12 space back: the upload is accepted again", d.get("state") == "ok" and c == 200 and r.get("state") in ("preparing", "ready"), f"{d.get('state')} {c} {r.get('state')}")
    hls = os.path.join(os.path.dirname(temp), "web", "hls")
    check("13 the closed recording kept what was recorded", name and os.path.isdir(os.path.join(hls, name)) and any(os.scandir(os.path.join(hls, name))), name)
else:
    lib = sys.argv[2]
    d = wait(lambda: (lambda x: x if x.get("libraryBytes", -1) >= 0 else None)(disk()), 10) or {}
    kept = sorted(os.listdir(lib))
    check("1 over the limit at the start: the oldest folders went", "old-1" not in kept and "old-2" not in kept, str(kept))
    check("2 the recent one stayed", "recent" in kept, str(kept))
    check("3 /api/media/disk shows the limit and what went", d.get("libraryMaxBytes") == 2**20 and d.get("removed") == 2 and d.get("libraryBytes", 0) <= 2 * 2**20,
          f"removed {d.get('removed')}, library {d.get('libraryBytes')}")
    log_lines = http("GET", "/api/health/log/info")[1].get("lines", [])
    check("4 the log names each deleted folder", sum("over its limit" in l and "deleted" in l for l in log_lines) == 2)
finish()
