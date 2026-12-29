"""What the log says about memory by itself (appserver_memory.h): the xplatbase instance in use, growth
that nobody announced, in the server and in the media process, and a module with its own copy of the
library. The server starts with APPSERVER_TEST_HOOKS=1 and APPSERVER_TEST_WATCH_S=6 (a window of 6 s
instead of 1 min), and without the VP9 codec.
    t18_memory.py <file that is not a codec and carries its own xplatbase> <where it goes, as the VP9 codec> <a.mp4>"""
import json, re, shutil, sys, time
from common import check, finish, http, log_lines, upload, wait

INTRUDER, PLACE, VIDEO = sys.argv[1:4]
MEDIA = re.compile(r"\[media pid=(\d+)\]")
ADDR = r"\S+\+0x[0-9A-F]+ \(0x[0-9A-F]+\)"


def lines(*words, level="info"): return [l for l in log_lines(level) if all(w in l for w in words)]


def first(seconds, *words, level="info"): return (wait(lambda: lines(*words, level=level), seconds, 0.3) or [""])[-1]


def scanned(seconds, *words):
    """The place the scan points to or, on Linux, the line that says there is no scan. Both at once: the
    requests of the wait itself push the older lines out of the answer."""
    return wait(lambda: lines(*words, "created at") or lines(*words, "exists only on Windows"), seconds, 0.3) or [""]


def health(): return http("GET", "/api/health")[1]


# the instance of each process
own = [l for l in wait(lambda: (lambda x: x if len(x) >= 2 else [])(lines("[memory]", "pool instance")), 10) or []]
srv, med = [l for l in own if not MEDIA.search(l)], [l for l in own if MEDIA.search(l)]
check("1 the server says which instance it uses, readable, and that it is single", len(srv) == 1 and re.search(ADDR + r", pid \d+, single, from ", srv[0]), srv)
check("2 the media process says its own, with its pid", len(med) == 1 and re.search(ADDR + r", pid \d+, single, from ", med[0]) and MEDIA.search(med[0])[1] in med[0].split("] pool instance")[1], med)
h = health()
check("3 the same in /api/health, for both", h["instances"]["count"] == 1 and h["instances"]["self"] in srv[0] and h["media"]["poolInstances"] == 1 and h["media"]["poolInstance"] in med[0],
      f"{h['instances']}, media {h['media'].get('poolInstance')}")

# a normal session: its balance, in both processes, and no warning
vid = upload(VIDEO)[1]["id"]
wait(lambda: http("GET", f"/api/start/state/{vid}")[1].get("state") == "ready", 60)
s = http("POST", "/api/realtime/session", f"video={vid}&mode=live", "text/plain")[1]
time.sleep(1.5)
http("POST", f"/api/realtime/close/{s.get('id')}", "", "text/plain")
b = first(10, "[media]", "s=" + str(s.get("tag") or ""), "session closed after")
check("4 the media process gives the balance of the session and of the preparation", "[media pid=" in b and lines("s=prepare-", "session closed after"), b)
time.sleep(14)       # two windows
check("5 work that ends well warns about nothing", not lines("memory", "above") and not lines("did not come back"), lines("memory", "above")[:2])

# a route that leaks and says nothing: before, nothing appeared
http("POST", "/api/health/leak-test/80000/plain", "")
w = first(30, "[memory]", "keeps above where it was", level="warn")
grew = re.search(r"\+(\d+) blocks", w)
check("6 a route that leaks without a session: the server warns by itself", grew and 79000 < int(grew[1]) < 90000 and not MEDIA.search(w), w)
ev = re.search(r"#(\d+) ", w)
scan = scanned(60, f"event #{ev[1] if ev else '?'}")[-1]
check("7 and the scan points to the code (Linux: says there is no scan)", "appserver_health_route" in scan or "only on Windows" in scan, scan)

http("POST", "/api/health/leak-test/120000/session", "")
w = first(20, "s=leak-test", "did not come back", level="warn")
grew = re.search(r"\+(\d+) blocks", w)
check("8 a session that ended above the limit: warned a moment later, with its name", "[test]" in w and grew and int(grew[1]) > 119000, w)
b = first(1, "s=leak-test", "session closed after")
check("9 the balance itself says that it will be measured again", " INFO " in b and "above the limit" in b, b)

# the media process
http("POST", "/api/health/fault/media-leak/1", "")
w = first(30, "[media pid=", "keeps above where it was", level="warn")
check("10 a leak in the media process: warned, with the memory of that process", "[memory]" in w and w.count("mem live=") == 1, w)
scan = scanned(60, "[media pid=")[-1]
check("11 and its scan points to the code (Linux: says there is no scan)", "created at fault" in scan or "only on Windows" in scan, scan)

# a module with its own copy of the library, loaded as if it were a codec
shutil.copy2(INTRUDER, PLACE)
http("POST", f"/api/video/convert/{vid}/vp9", "", raw=True, timeout=60)
http("GET", f"/api/video/convert/{vid}/vp9", raw=True, timeout=60)
w = first(15, "[memory]", "SECOND pool instance", level="error")
check("12 a second instance is an ERROR, with the address and the file of both", MEDIA.search(w) and re.search(r"codec_vp9\S* \(0x[0-9A-F]+, unloaded\)|codec_vp9" + ADDR, w) and re.search("the first is " + ADDR, w), w)
m = wait(lambda: (lambda x: x if x.get("poolInstances", 0) > 1 else None)(health()["media"]), 5) or health()["media"]
check("13 and /api/health counts it", m.get("poolInstances") == 2, m.get("poolInstances"))
http("POST", "/api/health/fault/media-exit/1", "")
inc = wait(lambda: [i for i in http("GET", "/api/media/incidents")[1].get("incidents", []) if i.get("poolInstance")], 15) or [{}]
check("14 an incident keeps the instance and how many there were", inc[0].get("poolInstances") == 2 and re.search(ADDR, inc[0].get("poolInstance", "")), {k: inc[0].get(k) for k in ("kind", "poolInstance", "poolInstances")})
check("15 the new process starts with a single one", wait(lambda: health()["media"].get("state") == "up" and health()["media"].get("poolInstances") == 1, 20), health()["media"].get("poolInstances"))
finish()
