"""Shared helpers of the practical tests (T7 to T11): HTTP, checks, the result line, the native
client and the headless Chrome. Each test prints one line per check and ends with RESULTADO n/m."""
import json, os, re, subprocess, sys, time, urllib.request, urllib.error

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "..", "Core", "WebRtc", "test", "tools"))
BASE = os.environ.get("PRACTICAL_BASE", "http://127.0.0.1:1234")
BIN = os.environ.get("PRACTICAL_BIN", ".")
T0 = time.time()
results = []


def log(m):
    print(f"[{time.time() - T0:6.1f}s] {m}", flush=True)


def check(name, cond, info=""):
    results.append(bool(cond))
    log(f"{'OK  ' if cond else 'FAIL'} {name} {info}")
    return bool(cond)


def finish():
    log(f"RESULTADO: {sum(results)}/{len(results)}")
    sys.exit(0 if results and all(results) else 1)


def http(method, path, body=None, ctype="application/json", base=None, raw=False, timeout=60):
    if isinstance(body, (dict, list)):
        body = json.dumps(body)
    data = body.encode() if isinstance(body, str) else body
    r = urllib.request.Request((base or BASE) + path, data=data, method=method, headers={"Content-Type": ctype} if data is not None else {})
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            b = resp.read()
            return resp.status, (b if raw else json.loads(b or b"{}"))
    except urllib.error.HTTPError as e:
        b = e.read()
        if raw:
            return e.code, b
        try:
            return e.code, json.loads(b or b"{}")
        except Exception:
            return e.code, {}
    except Exception as e:
        return 0, {"error": str(e)}


def upload(path):
    with open(path, "rb") as f:
        data = f.read()
    return _upload(data, os.path.basename(path))


def _upload(data, name):
    r = urllib.request.Request(BASE + "/api/start/file", data=data, method="POST",
                               headers={"Content-Type": "application/octet-stream", "X-File-Name": name})
    try:
        with urllib.request.urlopen(r, timeout=300) as resp:
            return resp.status, json.loads(resp.read() or b"{}")
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"{}")


def wait(cond, seconds, step=0.5):
    end = time.time() + seconds
    while time.time() < end:
        v = cond()
        if v:
            return v
        time.sleep(step)
    return cond()


def stream_open(url, client="browser", latency="any", record=False):
    return http("POST", "/api/stream", {"url": url, "client": client, "latency": latency, "record": record})


def stream_ready(sid, seconds=300):
    """Waits for a DASH stream to be prepared (the server's plan says ready)."""
    def ready():
        c, p = http("GET", f"/api/stream/{sid}")
        return p if p.get("state") == "ready" or p.get("state") in ("failed", "cancelled") else None
    return wait(ready, seconds, 1.0) or {}


def realtime_sessions():
    return http("GET", "/api/realtime/state")[1].get("sessions")


def direct_client(args, seconds):
    exe = os.path.join(BIN, "direct_client.exe" if os.name == "nt" else "direct_client")
    p = subprocess.run([exe, *args, "--duration", str(seconds), "--json", "--quiet"], capture_output=True, text=True, timeout=seconds + 90)
    line = [l for l in p.stdout.splitlines() if l.startswith("RESULT ")]
    out = json.loads(line[-1][7:]) if line else {"ok": 0, "reason": (p.stdout + p.stderr)[-400:]}
    out["_stdout"] = p.stdout
    out["_code"] = p.returncode
    return out


def log_lines(level="info"):
    return http("GET", f"/api/health/log/{level}")[1].get("lines", [])


LINE = re.compile(r"^\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3} (DEBUG|INFO |WARN |ERROR) \[[^\]]+\]( s=\S+)?( r=\S+)? #\d+ ")


def browser(extra=None, url=None):
    from browser import Browser  # noqa: E402
    return Browser(extras=["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream", *(extra or [])], url=url or BASE + "/index.html")


# A page script that drives StreamPlayer (imported as a module) and returns what it saw.
PLAYER_JS = r"""
(async () => {
  const wait = ms => new Promise(z => setTimeout(z, ms));
  const { StreamPlayer } = await import('/components/stream/stream-player.js');
  const v = document.createElement('video'); v.muted = true; v.autoplay = true; v.playsInline = true;
  v.style.width = '640px'; v.style.height = '360px';
  const holder = document.createElement('div'); holder.appendChild(v); document.body.appendChild(holder);
  const p = new StreamPlayer();
  const seen = { events: [], states: [], effective: null, ai: 0, objects: 0, recovering: [], errors: [] };
  for (const k of ['state', 'effective', 'object', 'ai', 'recovering', 'ended', 'error'])
    p.addEventListener(k, e => {
      seen.events.push(k);
      if (k === 'state') seen.states.push(e.detail.state);
      if (k === 'effective') seen.effective = e.detail;
      if (k === 'ai') seen.ai++;
      if (k === 'object') seen.objects++;
      if (k === 'recovering') seen.recovering.push(e.detail.reason);
      if (k === 'error') seen.errors.push(e.detail.message);
    });
  const plan = await p.open(%URL%, v, %OPTS%);
  seen.plan = plan && plan.stream ? { id: plan.stream.id, protocol: plan.stream.protocol, kind: plan.connect.kind } : null;
  const t0 = performance.now(); let s1 = null;
  await wait(%HOLD% * 500);
  s1 = await p.stats();
  await wait(%HOLD% * 500);
  const s2 = await p.stats();
  seen.stats = s2; seen.framesGrew = (s2.frames || 0) - (s1.frames || 0);
  seen.playing = v.currentTime > 0 || (v.videoWidth > 0);
  seen.canvas = !!holder.querySelector('canvas');
  if (%CLOSE%) await p.close();
  window.__player = p; window.__seen = seen;
  return JSON.stringify(seen);
})()
"""


def play(nav, url, hold=8, opts=None, close=True):
    js = (PLAYER_JS.replace("%URL%", json.dumps(url)).replace("%OPTS%", json.dumps(opts or {}))
          .replace("%HOLD%", str(hold)).replace("%CLOSE%", "true" if close else "false"))
    return json.loads(nav.cdp.js(js, wait_for=True))
