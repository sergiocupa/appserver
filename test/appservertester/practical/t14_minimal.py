"""The smallest server (test/minimal_server): one call, every default. Started by run.py twice: open
and with login.    t14_minimal.py open <a.mp4> | login"""
import sys, time
from common import check, finish, http, log, stream_open, stream_ready

MODE = sys.argv[1]
if MODE == "open":
    c, s = http("GET", "/api/auth/status")
    check("1 login is there, public access", c == 200 and s.get("publicAccess") is True and s.get("needsSetup") is True, str(s))
    c, p = stream_open("file:" + sys.argv[2].replace("\\", "/"))
    check("2 a file by its path opens as a stream", c == 200 and p.get("connect", {}).get("kind") == "dash", f"{c} {p.get('state')} {p.get('message')}")
    q = stream_ready(p.get("stream", {}).get("id"), 90) if c == 200 else {}
    check("3 prepared in H.264", q.get("state") == "ready" and q.get("effective", {}).get("codec") == "h264", f"{q.get('state')} {q.get('effective')}")
    m, b = http("GET", q.get("connect", {}).get("manifest", "/x"), raw=True)
    check("4 the manifest is served and says avc1", m == 200 and b"avc1" in b, str(m))
    c, r = http("POST", "/api/start/room", {})
    check("5 a room is created", c == 200 and r.get("id"), f"{c} {r.get('state')}")
    c, d = http("GET", "/api/start/direct")
    check("6 the direct session is on", c == 200 and d.get("state") in ("ready", "no-source"), f"{c} {d.get('state')} port {d.get('port')}")
    c, b = http("GET", "/api/hello", raw=True)
    check("7 my own controller answers", c == 200 and b == b"hello from my controller", str(b[:40]))
    c, b = http("GET", "/api/ai", raw=True)
    check("8 my route replaces a ready one", c == 200 and b == b"my own ai route", str(b[:40]))
else:
    c, _ = http("GET", "/api/stream", raw=True)
    check("1 closed: the API asks for login", c == 401, str(c))
    c, _ = http("GET", "/api/hello", raw=True)
    check("2 my own controller is protected too", c == 401, str(c))
    import json, urllib.request
    from common import BASE
    def call(path, body=None, cookie=None):
        r = urllib.request.Request(BASE + path, data=json.dumps(body).encode() if body is not None else None, headers={"Content-Type": "application/json", **({"Cookie": cookie} if cookie else {})})
        try:
            with urllib.request.urlopen(r, timeout=20) as x: return x.status, x.headers.get("Set-Cookie", "")
        except urllib.error.HTTPError as e: return e.code, ""
    user = {"name": "admin-test", "password": "Practical-Test-1"}
    c, k = call("/api/auth/setup", user)
    if not k: c, k = call("/api/auth/login", user)
    check("3 the first user is created from this machine and signed in", c == 200 and k, str(c))
    c, _ = call("/api/stream", cookie=k.split(";")[0])
    check("4 signed in, the API answers", c == 200, str(c))
finish()
