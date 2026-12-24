"""T8.4: the native client with the same contract (stream_client_open over RTC direct), by URL.
    t7_native.py <media folder with a.mp4>      (PRACTICAL_BASE, PRACTICAL_BIN set by run.py)"""
import json, os, subprocess, sys
from common import BASE, BIN, check, finish, log, upload, http

MEDIA = sys.argv[1]


def stream_play(url, seconds=8):
    exe = os.path.join(BIN, "stream_play.exe" if os.name == "nt" else "stream_play")
    p = subprocess.run([exe, "--api", BASE, "--url", url, "--seconds", str(seconds)], capture_output=True, text=True, timeout=seconds + 90)
    line = [l for l in p.stdout.splitlines() if l.startswith("RESULT ")]
    r = json.loads(line[-1][7:]) if line else {"ok": 0, "error": (p.stdout + p.stderr)[-300:]}
    log(f"   {url}: {r}")
    return r


c, up = upload(os.path.join(MEDIA, "a.mp4"))
vid = up.get("id", "")
check("1 library video for the test", c == 200 and vid)

r = stream_play(f"file:{vid}")
check("2 file: by URL: video arrives, with its objects", r.get("ok") == 1 and r.get("video", 0) > 50 and r.get("objects", 0) > 0 and r.get("protocol") == "rtc-direct",
      f"{r.get('video')} frames, {r.get('objects')} objects")
r = stream_play("camera:")
check("3 camera: by URL: the client asks for the camera and video arrives", r.get("ok") == 1 and r.get("video", 0) > 30 and r.get("keys", 0) >= 1,
      f"{r.get('video')} frames, {r.get('keys')} keys")
r = stream_play("room:abc", 4)
check("4 room: for a native client fails at once with the server's reason", r.get("ok") == 0 and r.get("reconnections") == 0 and "native" in r.get("error", ""),
      r.get("error"))
r = stream_play("file:nao-existe", 4)
check("5 unknown video fails with a reason, without retrying", r.get("ok") == 0 and r.get("reconnections") == 0 and r.get("error"), r.get("error"))
c, st = http("GET", "/api/direct")
check("6 after closing, no direct session left", len(st.get("sessions", [])) == 0, str(st.get("sessions")))
finish()
