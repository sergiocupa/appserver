"""T7.1, T7.3, T8.1, T8.3: stream by URL. The same call (POST /api/stream) and the same page class
(StreamPlayer) for every source; the server picks the protocol. Coordination, not protocols.

    t6_stream.py <media folder with a.mp4>     (run.py sets PRACTICAL_BASE and PRACTICAL_BIN)
Needs a camera on the server (or the camera checks fail with the reason)."""
import os, sys, time
from common import check, finish, http, log, upload, stream_open, stream_ready, realtime_sessions, wait, direct_client, browser, play

MEDIA = sys.argv[1]
A = os.path.join(MEDIA, "a.mp4")
A_SERVER = os.environ.get("PRACTICAL_SERVER_MEDIA", MEDIA).replace("\\", "/") + "/a.mp4"   # the same file, as the server sees it (WSL)

# ---------------------------------------------------------------- the decision, by the API (T8.1)
c, up = upload(A)
vid = up.get("id", "")
check("1 upload gives the library id", c == 200 and vid, up.get("state"))

c, p = stream_open(f"file:{vid}")
check("2 file: in a browser -> DASH", c == 200 and p["stream"]["protocol"] == "dash" and p["connect"]["kind"] == "dash",
      f"{p.get('state')} / {p['stream'].get('reason') if p.get('stream') else p}")
file_sid = p.get("stream", {}).get("id", "")
ready = stream_ready(file_sid)
check("3 the plan read again says when the DASH is ready, with the manifest", ready.get("state") == "ready" and ready.get("connect", {}).get("manifest"),
      ready.get("state"))

c, p = stream_open(f"file:{vid}", latency="low")
check("4 file: with latency low -> WebRTC from the library", c == 200 and p["connect"]["kind"] == "webrtc-receive" and p["connect"]["body"] == f"video={vid}")
http("POST", f"/api/stream/{p['stream']['id']}/close", "")

c, p = stream_open(A_SERVER)
check("5 a path on the server (no scheme) is the same video: reused, not a new one",
      c == 200 and p.get("source", {}).get("id") == vid, f"id {p.get('source', {}).get('id')} reused={p.get('source', {}).get('reused')}")
if p.get("stream"): http("POST", f"/api/stream/{p['stream']['id']}/close", "")

c, p = stream_open(f"file:{vid}", client="native")
check("6 file: for a native client -> RTC direct with address and command", c == 200 and p["connect"]["kind"] == "rtc-direct" and p["connect"].get("server"),
      p.get("connect", {}).get("server"))
if p.get("stream"): http("POST", f"/api/stream/{p['stream']['id']}/close", "")

c, cam = stream_open("camera:")
check("7 camera: in a browser -> WebRTC with the session body ready", c == 200 and cam["connect"]["kind"] == "webrtc-receive" and cam["connect"]["body"].startswith("camera="),
      cam.get("message"))
if cam.get("stream"): http("POST", f"/api/stream/{cam['stream']['id']}/close", "")

c, p = stream_open("browser:", record=False)
check("8 browser: -> WebRTC, the browser sends", c == 200 and p["connect"]["kind"] == "webrtc-send")
if p.get("stream"): http("POST", f"/api/stream/{p['stream']['id']}/close", "")
c, p = stream_open("browser:", client="native")
check("9 browser: for a native client: refused with the next step", c == 400 and p.get("next") == "use-browser", p.get("message"))

c, room = http("POST", "/api/start/room", {"name": "t6"})
c, p = stream_open(f"room:{room.get('id')}")
check("10 room: -> room subscription with signalling and state", c == 200 and p["connect"]["kind"] == "room-subscribe" and p["connect"].get("state"), p.get("state"))
if p.get("stream"): http("POST", f"/api/stream/{p['stream']['id']}/close", "")

c1, p1 = stream_open("rtsp://10.0.0.1/cam")
c2, p2 = stream_open("xyz:abc")
c3, p3 = stream_open("")
check("11 refusals say why: rtsp 501, unknown 400, empty 400", (c1, c2, c3) == (501, 400, 400) and p1.get("state") == "unsupported", f"{c1} {c2} {c3}")

c, lst = http("GET", "/api/stream")
check("12 GET /api/stream lists the open streams", c == 200 and any(s.get("id") == file_sid for s in lst.get("streams", [])))

# ---------------------------------------------------------------- old routes (T7.3)
old = [("/api/realtime/state", 200), ("/api/rooms/state", 200), ("/api/direct", 200), ("/api/session/list", 200), (f"/api/start/state/{vid}", 200)]
bad = [(r, http("GET", r)[0]) for r, want in old if http("GET", r)[0] != want]
check("13 the old routes answer as before", not bad, str(bad))

# ---------------------------------------------------------------- the page: StreamPlayer (T8.1, T8.3, T7.1)
with browser() as nav:
    log(f"   browser {nav.version()}")
    d = play(nav, f"file:{vid}", hold=8)
    log(f"   file: {d}")
    check("14 file: plays in the page (DASH), with state and effective", d["plan"] and d["plan"]["protocol"] == "dash" and d["playing"]
          and "playing" in d["states"] and d["effective"], f"states {d['states']}")
    w = play(nav, "camera:", hold=8)
    log(f"   camera: {w}")
    check("15 camera: plays in the same page (WebRTC), frames arriving", w["plan"] and w["plan"]["protocol"] == "webrtc" and w["framesGrew"] > 20,
          f"{w['framesGrew']} frames in 4 s; {w['errors']}")
    same = {"state", "effective"} <= set(d["events"]) and {"state", "effective"} <= set(w["events"])
    check("16 the same events in DASH and WebRTC", same, f"dash {sorted(set(d['events']))} webrtc {sorted(set(w['events']))}")
    time.sleep(3)
    gone = http("GET", f"/api/stream/{w['plan']['id']}")[0] if w["plan"] else 0
    check("17 close(): the server forgets the stream and the WebRTC session", gone == 404 and realtime_sessions() == 0, f"stream {gone}, sessions {realtime_sessions()}")
    r = play(nav, f"room:{room.get('id')}", hold=4)
    check("18 room: without a publisher: the page waits, no error", r["plan"] and r["plan"]["kind"] == "room-subscribe" and not r["errors"], f"states {r['states']}")

    # T7.1: the four modes at the same time
    cam_live = play(nav, "camera:", hold=4, close=False)
    dash_live = play(nav, f"file:{vid}", hold=4, close=False)
    c, nat = stream_open(f"file:{vid}", client="native")
    res = direct_client(nat["connect"]["command"].split()[1:], 8)
    check("19 four modes together: RTC direct receives while the page plays camera and file", res.get("ok") == 1 or res.get("video", 0) > 50,
          f"direct {res.get('reason')} video {res.get('video')}")
    c, rs = http("GET", f"/api/start/room/{room.get('id')}")
    check("20 ... and the room keeps its own state", c == 200 and rs.get("state"), rs.get("state"))
    check("21 ... and the camera session is still there", (realtime_sessions() or 0) >= 1, str(realtime_sessions()))
    nav.cdp.js("(async()=>{ await window.__player.close(); return 1; })()", wait_for=True)
http("POST", f"/api/start/room/{room.get('id')}/end", {"token": room.get("organizer", {}).get("token")})
# the browser process ends without a goodbye: the server lets go when ICE consent expires (~30 s)
gone = wait(lambda: realtime_sessions() == 0, 45, 1)
check("22 closing the page releases everything (no WebRTC session)", gone, str(realtime_sessions()))
finish()
