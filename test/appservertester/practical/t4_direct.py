"""Practical tests of the direct RTC client: coordination, not protocol.
The native client (direct_client) connects ONLY with what /api/start/direct shows."""
import json, os, shlex, subprocess, sys, time, urllib.request, urllib.error

BIN = os.environ.get("PRACTICAL_BIN", ".")   # folder with direct_client(.exe); run.py sets it
BASE = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
T0 = time.time()
results = []

def log(m): print(f"[{time.time()-T0:5.1f}s] {m}", flush=True)
def check(name, cond, info=""):
    results.append(bool(cond)); log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")

def http(method, path, body=None, base=BASE):
    data = json.dumps(body).encode() if body is not None else None
    r = urllib.request.Request(base + path, data=data, method=method, headers={"Content-Type": "application/json"} if data else {})
    try:
        with urllib.request.urlopen(r, timeout=60) as resp: return resp.status, json.loads(resp.read() or b"{}")
    except urllib.error.HTTPError as e:
        try: return e.code, json.loads(e.read() or b"{}")
        except Exception: return e.code, {}

def client(cmd, seconds, extra=()):
    """Runs the line the server showed (only the name is replaced by the path of the program)."""
    args = shlex.split(cmd)
    args[0] = os.path.join(BIN, "direct_client.exe" if os.name == "nt" else "direct_client")
    args += ["--duration", str(seconds), "--json", "--quiet", *extra]
    p = subprocess.run(args, capture_output=True, text=True, timeout=seconds + 60)
    line = [l for l in p.stdout.splitlines() if l.startswith("RESULT ")]
    return json.loads(line[-1][7:]) if line else {"ok": 0, "reason": (p.stdout + p.stderr)[-300:]}

def direct_sessions(): return http("GET", "/api/direct")[1].get("sessions", [])

if len(sys.argv) > 2 and sys.argv[2] == "off":
    c, r = http("GET", "/api/start/direct")
    check("10 service off: state inactive and how to turn it on", c == 503 and r.get("state") == "inactive" and r.get("next") == "enable", r.get("message"))
    sys.exit(0 if all(results) else 1)
if len(sys.argv) > 2 and sys.argv[2] == "empty":
    c, r = http("GET", "/api/start/direct")
    check("11 no video in the library: no-source, service up", c == 200 and r.get("state") == "no-source" and r.get("port"), f"{r.get('state')} / {r.get('message')}")
    c, r = http("POST", "/api/start/direct", {"source": "file"})
    check("12 asking for a file without a video: refused, with the next step", c == 404 and r.get("next") == "select-file", r.get("message"))
    c, r = http("POST", "/api/start/direct", {"source": "camera"})
    o = client(r.get("connect", {}).get("command", "x"), 6) if r.get("state") == "ready" else {}
    check("13 no video, with a camera: connects and receives", r.get("state") == "ready" and o.get("video", 0) > 30 and o.get("ok"), f"{o.get('video')} frames, {o.get('reason')}")
    sys.exit(0 if all(results) else 1)

if len(sys.argv) > 2 and sys.argv[2] == "detail":
    # a camera image that only fits in the rate at the lowest quality, on the software encoder: the encoder used to go
    # over the rate, the connection dropped what did not fit and the video froze seconds after opening (29/12/2026)
    c, r = http("POST", "/api/start/direct", {"source": "camera"})
    csv = os.path.join(BIN, "detail.csv")
    o = client(r.get("connect", {}).get("command", "x"), 12, ["--series", csv]) if r.get("state") == "ready" else {}
    rows = [l.split(",") for l in open(csv, encoding="utf-8").read().splitlines()[1:]] if os.path.isfile(csv) else []
    fps, lost = [int(x[4]) for x in rows][1:-1], int(rows[-1][16]) if rows else -1
    check("14 detailed camera on the CPU: no second without video", len(fps) >= 8 and min(fps) >= 10, f"frames per second {fps}")
    check("15 and no packet lost", lost == 0, f"{lost} lost")
    log_text = open(os.path.join(BIN, "appserver.log"), encoding="utf-8", errors="replace").read()
    check("16 the Acceleration option holds for the direct camera", "H.264 encoder openh264" in log_text and "encoder mf-hw" not in log_text)
    # two clients on one camera, the second in the middle of the first: they used to take the camera from each
    # other, each one without video for 3 to 4 s at a time (30/12/2026). The simulated one has a single owner too.
    import threading
    cmd, got = r.get("connect", {}).get("command", "x"), [{}, {}]
    names = [os.path.join(BIN, f"two{i}.csv") for i in range(2)]
    def viewer(i):
        time.sleep(3 * i); got[i] = client(cmd, 12 - 3 * i, ["--series", names[i]])
    both = [threading.Thread(target=viewer, args=(i,)) for i in range(2)]
    for b in both: b.start()
    for b in both: b.join()
    series = [[int(l.split(",")[4]) for l in open(n, encoding="utf-8").read().splitlines()[1:]][1:-1] if os.path.isfile(n) else [] for n in names]
    check("17 two clients on the same camera: both with video all the time", all(len(x) >= 6 and min(x) >= 10 for x in series), f"frames per second {series[0]} and {series[1]}")
    log_text = open(os.path.join(BIN, "appserver.log"), encoding="utf-8", errors="replace").read()
    check("18 and the camera was opened once for both", "sharing it with 1 other" in log_text and "camera without frames" not in log_text)
    sys.exit(0 if all(results) else 1)

# --- file
c, r = http("GET", "/api/start/direct")
check("1 state and how to connect", c == 200 and r.get("state") == "ready" and r.get("connect", {}).get("command"), f"{r.get('connect', {}).get('command')} · {r.get('addresses')}")
cmd = r["connect"]["command"]
video = r.get("video")
o = client(cmd, 6)
check("2 the native client, only with the data shown, receives the file's video", o.get("ok") and o.get("video", 0) > 60 and o.get("wrong_object") == 0, f"{o.get('video')} frames, {o.get('reason')}")

c, r = http("POST", "/api/start/direct", {"source": "file", "video": "missing"})
check("3 missing video: refused beforehand, the source does not change", c == 404 and r.get("state") == "not-found" and r.get("video") == video and r.get("source") == "file", r.get("message"))
c, r = http("POST", "/api/start/direct", {"source": "camera", "device": "missing"})
check("4 missing camera: refused beforehand, the source does not change", c == 404 and r.get("next") == "select-device" and r.get("source") == "file", r.get("message"))

# --- camera
c, r = http("POST", "/api/start/direct", {"source": "camera"})
check("5 choosing the server's camera", c == 200 and r.get("source") == "camera" and r.get("state") == "ready", f"{r.get('device', {}).get('name')}")
import threading
mid = {}
def watch():
    time.sleep(5); mid.update(http("GET", "/api/start/direct")[1]); mid["s"] = direct_sessions()
t = threading.Thread(target=watch); t.start()
o = client(cmd, 9)
t.join()
cs = mid.get("s") or [{}]
check("6 the client receives the camera (H.264 encoded on the fly)", o.get("ok") and o.get("video", 0) > 60, f"{o.get('video')} frames, {o.get('reason')}, {cs[0].get('width')}x{cs[0].get('height')}@{cs[0].get('fps')}")
check("7 meanwhile the page sees the client on the camera", mid.get("cameraSessions") == 1, f"cameraSessions={mid.get('cameraSessions')}")
time.sleep(2)
c, r = http("GET", "/api/start/direct")
check("8 disconnecting releases the camera", r.get("sessions") == 0 and r.get("cameraSessions") == 0, f"sessions={r.get('sessions')}")
o = client(cmd, 6)
check("9 connecting again receives again", o.get("ok") and o.get("video", 0) > 30, f"{o.get('video')} frames")
# the released camera opens another way (the browser's WebRTC session)
c, s = http("POST", "/api/start/camera", {})
c2, ss = (0, {})
if s.get("session"):
    rq = urllib.request.Request(BASE + s["session"]["url"], data=s["session"]["body"].encode(), method="POST", headers={"Content-Type": "text/plain"})
    try:
        with urllib.request.urlopen(rq, timeout=60) as resp: c2, ss = resp.status, json.loads(resp.read())
    except urllib.error.HTTPError as e: c2 = e.code
    if ss.get("id"): http("POST", f"/api/realtime/close/{ss['id']}", {})
check("9b after the RTC client the camera opens again (browser session)", c2 == 200 and ss.get("width", 0) > 0, f"{c2} {ss.get('width')}x{ss.get('height')}")

# changing inside the session: file -> camera and camera -> file
http("POST", "/api/start/direct", {"source": "file", "video": video})
o = client(cmd, 8, ["--send", "open camera"])
check("9c 'open camera' on a client of the file changes to the camera", o.get("ok") and o.get("reply", "").startswith("opened camera"), f"reply='{o.get('reply')}' {o.get('video')} frames")
http("POST", "/api/start/direct", {"source": "camera"})
o = client(cmd, 8, ["--send", f"open {video}"])
check("9d 'open <id>' on a client of the camera goes back to the file", o.get("ok") and o.get("reply") == f"opened {video}", f"reply='{o.get('reply')}' {o.get('video')} frames")
time.sleep(2)
c, r = http("GET", "/api/start/direct")
check("9e nothing is left open at the end", r.get("sessions") == 0 and r.get("cameraSessions") == 0)
http("POST", "/api/start/direct", {"source": "file", "video": video})

log(f"RESULT: {sum(results)}/{len(results)}")
sys.exit(0 if all(results) else 1)
