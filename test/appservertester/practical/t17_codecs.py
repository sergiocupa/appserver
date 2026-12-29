"""The codecs are plugins: added and removed with the server running. Started by run.py, with a server
that starts without the VP9 one:
    t17_codecs.py <server's folder, seen from here> <folder with the VP9 files> <a.mp4>
                  <vp9.webm>"""
import glob, json, os, shutil, sys, threading, time, urllib.request
from common import BASE, browser, check, finish, http, play, upload, wait

HERE, STORE, VIDEO, WEBM = sys.argv[1:5]
FILES = [os.path.basename(f) for f in glob.glob(os.path.join(STORE, "*"))]


def codecs(): return {c["name"]: c for c in http("GET", "/api/media/codecs")[1].get("codecs", [])}


class Convert(threading.Thread):
    """A conversion to VP9, followed by its events."""
    def __init__(self, vid):
        super().__init__(daemon=True); self.vid, self.text = vid, ""; self.start()

    def run(self):
        with urllib.request.urlopen(f"{BASE}/api/video/convert/{self.vid}/vp9", timeout=200) as r:
            for l in r: self.text += l.decode("utf-8", "replace")

    def has(self, *words): return any(w in self.text for w in words)


def tail(t): return " ".join(t.split())[-170:]


def replaceable():
    """Every VP9 file can be replaced: on Windows a loaded library cannot."""
    try:
        for f in FILES:
            p = os.path.join(HERE, f)
            os.replace(p, p + ".old"); shutil.copy2(os.path.join(STORE, f), p); os.remove(p + ".old")
        return True
    except OSError as e:
        return str(e)


up = lambda: {k for k, v in codecs().items() if v["state"] == "loaded"}
wait(lambda: len(up()) >= 3, 10, 0.1)
check("0 before any request, H.264, AAC and Opus are loaded, and only them", up() == {"h264", "aac", "opus"}, str(up()))
vid = upload(VIDEO)[1]["id"]
wait(lambda: http("GET", f"/api/start/state/{vid}")[1].get("state") == "ready", 60)
c = codecs()
check("1 without the file the codec is not listed; the others are", "vp9" not in c and "h264" in c, str({k: v["state"] for k, v in c.items()}))
x = Convert(vid); x.join(60)
check("2 asked for, the page is told that it is not installed", x.has("not installed"), tail(x.text))

def live(v):
    rq = urllib.request.Request(f"{BASE}/api/realtime/session", data=f"video={v}&mode=live".encode(), method="POST", headers={"Content-Type": "text/plain"})
    try:
        with urllib.request.urlopen(rq, timeout=60) as r: return json.loads(r.read())
    except urllib.error.HTTPError as e: return json.loads(e.read())


webm = upload(WEBM)[1]["id"]
r = live(webm)
check("2b a live session that needs it is refused with the same reason", not r.get("ok") and "not installed" in r.get("error", ""), r.get("error"))
# the upload prepares the video by itself and needs VP9 too: let it give up before the file is there
wait(lambda: http("GET", f"/api/start/state/{webm}")[1].get("state") != "preparing", 30, 0.1)
for f in FILES: shutil.copy2(os.path.join(STORE, f), HERE)
c = codecs()
check("3 copied to the folder, it is there with no command", c.get("vp9", {}).get("state") == "available", str(c.get("vp9")))
r = live(webm)
check("3b and the live session opens", r.get("ok"), str(r)[:120])
http("POST", f"/api/realtime/close/{r.get('id')}", {})
pid = http("GET", "/api/health")[1]["media"].get("pid")
x = Convert(vid)
used = wait(lambda: [u for u in codecs()["vp9"]["users"] if vid in u["session"]], 20, 0.05)   # the WebM may still be in preparation
check("4 the next request loads it, in the same process", used and http("GET", "/api/health")[1]["media"].get("pid") == pid, str(used))

s, ss = http("POST", "/api/start/camera", {})
rq = urllib.request.Request(BASE + ss["session"]["url"], data=ss["session"]["body"].encode(), method="POST", headers={"Content-Type": "text/plain"})
with urllib.request.urlopen(rq, timeout=60) as r: cam = json.loads(r.read())

st, r = http("POST", "/api/media/codecs/unload?name=vp9", "")
check("5 removal in use: refused, saying who uses it", st == 409 and r["result"] == "in-use" and any(vid in u["session"] for k in r["codecs"] if k["name"] == "vp9" for u in k["users"]), f"{st} {r.get('error')}; {[u for k in r.get('codecs', []) if k['name'] == 'vp9' for u in k['users']]}")
check("6 and the work goes on", not x.has("event: error", "removed"), tail(x.text))
st, r = http("POST", "/api/media/codecs/unload?name=vp9&force=1", "")
check("7 forced: the session is ended and the codec leaves", st == 200 and r["ok"] and not r["mediaRestarted"] and any(vid in u["session"] for u in r["ended"]), f"{st} {r.get('result')} in {r.get('ms')} ms, ended {[u['session'] for u in r.get('ended', [])]}")
x.join(20)
check("8 the page is told why", x.has("removed"), tail(x.text))
check("9 the files can be replaced", replaceable() is True, str(replaceable()))
m = http("GET", "/api/health")[1]["media"]
cs = http("GET", f"/api/realtime/state/{cam.get('id')}")[1]
check("10 the camera's session, of another codec, was not touched", m.get("pid") == pid and cs.get("ok") and cs.get("mediaRecoveries") == 0, f"recoveries {cs.get('mediaRecoveries')}")
x = Convert(vid); x.join(60)
check("11 removed, it stays out although the file is there", x.has("removed") and codecs()["vp9"]["state"] == "removed", tail(x.text))
st, r = http("POST", "/api/media/codecs/load?name=vp9", "")
check("12 taken back, and only it", st == 200 and [k["state"] for k in r["codecs"] if k["name"] == "vp9"] == ["loaded"] and any(k["state"] == "available" for k in r["codecs"]), str({k["name"]: k["state"] for k in r["codecs"]}))
x = Convert(vid); x.join(150)
check("13 and it works again", x.has("done") and not x.has("removed", "event: error"), tail(x.text))
bad = [http(*a)[0] for a in (("GET", "/api/media/codecs/unload?name=vp9"), ("POST", "/api/media/codecs/unload", ""), ("POST", "/api/media/codecs/unload?name=../x", ""), ("POST", "/api/media/codecs/unload?name=nope", ""), ("POST", "/api/media/codecs/what", ""))]
check("14 wrong requests are refused", bad == [405, 400, 400, 404, 400], str(bad))
http("POST", f"/api/realtime/close/{cam.get('id')}", {})
wait(lambda: not codecs()["vp9"]["users"], 60)          # the preparation of the WebM is over
with browser() as nav:
    p = play(nav, f"file:{webm}", hold=2, opts={"latency": "low"}, close=False)
    check("15 the page plays the VP9 file live", p["plan"] and p["plan"]["protocol"] == "webrtc" and p["framesGrew"] > 10, f"{p['framesGrew']} frames; {p['errors']}")
    who = codecs()["vp9"]["users"]
    check("16 the list says it is a live session", len(who) == 1 and who[0]["kind"] != "prepare", str(who))
    st, r = http("POST", "/api/media/codecs/unload?name=vp9&force=1", "")
    check("17 forced: the live session ends and the codec leaves", st == 200 and len(r["ended"]) == 1 and not r["mediaRestarted"] and replaceable() is True, f"{r.get('result')} in {r.get('ms')} ms")
    seen = lambda: json.loads(nav.cdp.js("JSON.stringify(window.__seen)"))
    nav.cdp.js("window.__player.addEventListener('error', e => window.__seen.errors.push(e.detail.message)); 1")
    told = wait(lambda: seen()["errors"], 40)
    check("18 the page is told", told and any("removed" in str(t) for t in told), f"{told}; {seen()['events'][-6:]}")
finish()
