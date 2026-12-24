"""T9.1, T9.2, T9.3: the server log. Needs a server started with APPSERVER_TEST_HOOKS=1 and an
appserver.log pre-filled above 8 MB (run.py does both), so the first line rotates it.
    t8_log.py <server bin folder> <media folder>"""
import os, re, sys, time
from common import LINE, check, finish, http, log, log_lines, upload, stream_open, direct_client, wait

BINDIR, MEDIA = sys.argv[1], sys.argv[2]
LOGF = os.path.join(BINDIR, "appserver.log")

# T9.1 format and rotation
http("GET", "/api/health")    # a request: lines in the new file after the rotation
text = wait(lambda: (lambda s: s if len(s.splitlines()) > 3 else "")(open(LOGF, encoding="utf-8", errors="replace").read()), 10) or ""
lines = [l for l in text.splitlines() if l.strip()]
check("1 appserver.log next to the executable, new lines in it", len(lines) > 3, f"{len(lines)} lines")
bad = [l for l in lines if not LINE.match(l)]
check("2 every line has time, level, module, event number (and session/resource when there are)", not bad, bad[:2])
check("3 the pre-filled 8 MB file was rotated to appserver.log.1", os.path.exists(LOGF + ".1") and os.path.getsize(LOGF) < 8 * 1024 * 1024,
      f".1={os.path.exists(LOGF + '.1')} size={os.path.getsize(LOGF)}")
c, j = http("GET", "/api/health/log/info")
check("4 GET /api/health/log gives the lines and the counts", c == 200 and j.get("lines") and "counts" in j, f"{len(j.get('lines', []))} lines, {j.get('counts')}")
c, j = http("GET", "/api/health/log/warn")
check("5 ... filtered by level", c == 200 and all((" WARN " in l or " ERROR" in l) for l in j.get("lines", [])))

# T9.3 balance of sessions that end well
c, up = upload(os.path.join(MEDIA, "a.mp4"))
vid = up.get("id", "")
c, nat = stream_open(f"file:{vid}", client="native")
direct_client(nat["connect"]["command"].split()[1:], 5)
time.sleep(2)
closed = [l for l in log_lines() if "[direct]" in l and "session closed" in l]
check("6 RTC direct session: balance with nothing left", closed and "0 thread(s), 0 connection(s), 0 device(s)" in closed[-1] and " INFO " in closed[-1],
      closed[-1] if closed else "no balance line")
c, s = http("POST", "/api/realtime/session", f"video={vid}", "text/plain")
http("POST", f"/api/realtime/close/{s.get('id')}", "", "text/plain")
rt = wait(lambda: [l for l in log_lines() if "[realtime]" in l and "session closed" in l], 10)
check("7 WebRTC session: balance on close", bool(rt), rt[-1] if rt else "")

# T9.2 provoked leak: warning with the memory snapshot and the scan
c, _ = http("POST", "/api/health/leak-test/80000", "")
w = wait(lambda: [l for l in log_lines("warn") if "left allocated on purpose" in l], 5)
check("8 the warning carries the pool snapshot and the change since the session started",
      w and re.search(r"mem live=\d+ reserved=[\d.]+MB, since session start \+\d+ blocks", w[-1]), w[-1] if w else "")
# the scan (mem_leak_watch) exists only on Windows: a Linux server says so in the log, once, for the event
scan = wait(lambda: [l for l in log_lines() if "scan for event #" in l or "mem_leak_watch exists only on Windows" in l], 120, 2)
linux = bool(scan) and "only on Windows" in scan[-1]
check("9 the change above the limit ran ONE scan, referring to the event (Linux: the line saying there is no scan)", bool(scan), scan[-1] if scan else "no scan line in 120 s")
sites = [l for l in log_lines() if "created at" in l]
check("10 the scan points where the suspect blocks were created (Windows only)", bool(sites) or linux, sites[0] if sites else "Linux server: no scan")
finish()
