"""Practical coordination tests of the first use (docs/plano-primeiro-uso-appserver.html, T1 to T11).

They check that the parts stay coordinated (state, next action, effective values, release on close),
not the protocols. Each run uses an ISOLATED server: a copy of the executable, its DLLs and the web
folder in a temporary folder, with its own library and users file. The user's library is not touched.

    python run.py --media <folder with a.mp4, b.mp4, c.mp4 and bad.mp4> [--bin x64/Release]
                  [--web test/appservertester/web] [--only t1,t3] [--keep]

  t1_file    Open file (DASH)            t2_users   user control (3 server starts)
  t3_camera  Use camera (headless Chrome with a fake camera; needs a camera on the server)
  t4_direct  RTC direct (native direct_client; 3 extra instances: service off, empty library and a detailed camera)
  t5_room    Create room (two headless Chrome)
  t6_stream  stream by URL: the decision, StreamPlayer, four modes together, old routes (T7.1, T7.3, T8.1, T8.3)
  t7_native  native client by URL (stream_play: stream_client_open) (T8.4)
  t8_log     the log: format, rotation, balance, provoked leak and scan (T9.1-T9.3; server with test hooks)
  t9_recover camera stall, encoder failing, orphan session (T10.1-T10.3; test hooks; ~5 min)
  t10_ai     AI entry point and a slow AI (T11.1, T11.2)
  t11_stop   Ctrl+C with a camera session and a preparation running (T7.2)
  t12_defaults  automatic mode and rate of the camera; server limits and requests (2 server starts)
  t13_forward   the camera's own H.264 without re-encoding (simulated camera)
  t14_minimal   test/minimal_server: one call, every default; open and with login
  t15_disk      disk: temporary left by a crash, disk nearly full (hook), library size limit (2 server starts)
  t16_isolation the media process: crash, hang and exit provoked, server killed, sessions recovering, single-process mode
  t18_memory    memory in the log: xplatbase instance, growth nobody announced, a module with its own copy
  T8.2 is t1 to t5 run again after the migration.

--camera raw|h264 replaces the server's camera by a simulated one in every server (machines without a
camera, WSL). t12 and t13 choose theirs.

Exit 0 when every selected test passes. Each test prints one line per check and a RESULT line.
"""
import argparse, json, os, re, shutil, socket, subprocess, sys, tempfile, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
EXE = "appservertester.exe" if os.name == "nt" else "appservertester"
MEDIA_EXE = "appserver-media.exe" if os.name == "nt" else "appserver-media"
T0 = time.time()
# --wsl: the server is the Linux build, run in WSL; the tests, Chrome and the clients stay on Windows
CAMERA = {"kind": ""}
WSL = {"on": False, "distro": "Ubuntu-24.04", "exe": None}


def linpath(p):
    """C:\\x\\y -> /mnt/c/x/y (the WSL view of a Windows path)."""
    p = os.path.abspath(p).replace("\\", "/")
    return f"/mnt/{p[0].lower()}{p[2:]}" if len(p) > 1 and p[1] == ":" else p


def wsl(*cmd, **kw):
    return subprocess.run(["wsl", "-d", WSL["distro"], "--", *cmd], capture_output=True, text=True, **kw)


def log(m):
    print(f"[run {time.time() - T0:6.1f}s] {m}", flush=True)


def seen_as():
    """The address the server sees this machine by: inside WSL it is the one of the virtual network."""
    if not WSL["on"]:
        return {}
    out = subprocess.run(["wsl", "-d", WSL["distro"], "--", "ip", "route", "show", "default"], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=20).stdout.split()
    return {"PRACTICAL_SEEN_AS": out[2]} if len(out) > 2 else {}


def lan_ip():
    if WSL["on"]:
        # the WSL machine's own address: reached from Windows, the request comes from a non-local address
        ip = wsl("hostname", "-I").stdout.split()
        return ip[0] if ip else "127.0.0.1"
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


SINGLE = {"on": False}     # --single: no media process, everything inside the server


class Server:
    """One isolated appservertester: own folder, own JSON, own library and users file."""

    def __init__(self, base, name, bin_dir, web_src, cfg, empty_web=False):
        self.dir = os.path.join(base, name)
        self.bin = os.path.join(self.dir, "bin")
        self.web = os.path.join(self.dir, "web")
        self.port = cfg.get("port", 1234)
        os.makedirs(self.bin, exist_ok=True)
        for f in os.listdir(bin_dir):
            src = os.path.join(bin_dir, f)
            if os.path.isfile(src) and (f in (EXE, MEDIA_EXE) or f.lower().endswith((".dll", ".so")) or f.startswith("lib")):
                shutil.copy2(src, self.bin)
        if WSL["on"]:
            shutil.copy2(WSL["exe"], os.path.join(self.bin, "appservertester"))
            linux_dir = os.path.dirname(WSL["exe"])   # the codec modules (libcodec_*.so) go next to it
            for f in os.listdir(linux_dir):
                if f == "appserver-media" or (f.startswith("libcodec_") and f.endswith(".so")):
                    shutil.copy2(os.path.join(linux_dir, f), self.bin)
        tools = os.path.join(bin_dir, "tools")
        for f in ("direct_client.exe", "direct_client", "stream_play.exe", "stream_play"):
            if os.path.isfile(os.path.join(tools, f)):
                shutil.copy2(os.path.join(tools, f), self.bin)
        if empty_web:
            os.makedirs(os.path.join(self.web, "hls"), exist_ok=True)
        elif not os.path.isdir(self.web):
            shutil.copytree(web_src, self.web, ignore=shutil.ignore_patterns("hls"))
            os.makedirs(os.path.join(self.web, "hls"), exist_ok=True)
        c = dict(cfg)
        if SINGLE["on"]:
            c["mediaProcess"] = False
        c["web"] = linpath(self.web) if WSL["on"] else self.web.replace("\\", "/")
        with open(os.path.join(self.bin, "appservertester.json"), "w", encoding="utf-8") as f:
            json.dump(c, f)
        self.log = os.path.join(self.dir, "server.log")
        self.proc = None

    def start(self, timeout=30, env=None, group=False):
        out = open(self.log, "a", encoding="utf-8")
        if CAMERA["kind"]:
            env = {"APPSERVERTESTER_CAMERA": CAMERA["kind"], **(env or {})}
        e = dict(os.environ)
        e.update(env or {})
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if group and os.name == "nt" else 0
        if WSL["on"]:
            # the Linux binary by its absolute path (stop() finds it by that path); the env vars go on the line
            exe = linpath(self.bin) + "/appservertester"
            # the tests reach it by the WSL machine's address, which the server sees as remote
            sets = [f"{k}={v}" for k, v in {"APPSERVER_HEALTH_ALLOW_REMOTE": "1", **(env or {})}.items()]
            self.proc = subprocess.Popen(["wsl", "-d", WSL["distro"], "--cd", linpath(self.bin), "--", "env", *sets, exe],
                                         cwd=self.bin, stdin=subprocess.DEVNULL,   # wsl.exe keeps reading it, and a test script sharing it would hang at its start
                                         stdout=out, stderr=subprocess.STDOUT, creationflags=flags)
        else:
            self.proc = subprocess.Popen([os.path.join(self.bin, EXE)], cwd=self.bin, stdout=out, stderr=subprocess.STDOUT, env=e, creationflags=flags)
        end = time.time() + timeout
        while time.time() < end:
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{self.port}/api/health", timeout=2)
                return
            except Exception:
                if self.proc.poll() is not None:
                    raise RuntimeError(f"server exited early, see {self.log}")
                time.sleep(0.5)
        raise RuntimeError(f"server did not answer in {timeout}s, see {self.log}")

    def signal_linux(self, sig):
        """In WSL, ends the Linux server itself (terminating wsl.exe would leave it running): by its path."""
        wsl("pkill", f"-{sig}", "-f", "^" + linpath(self.bin) + "/appservertester")

    def stop(self):
        if WSL["on"] and self.proc and self.proc.poll() is None:
            self.signal_linux("TERM")
            try:
                self.proc.wait(15)
            except subprocess.TimeoutExpired:
                self.signal_linux("KILL")
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.proc = None


def run(script, args, env=None, timeout=900):
    log(f"--- {script} {' '.join(args)}")
    e = dict(os.environ)
    e.update(env or {})
    try:
        r = subprocess.run([sys.executable, os.path.join(HERE, script), *args], env=e, timeout=timeout)
        return r.returncode == 0
    except subprocess.TimeoutExpired:
        log(f"TIMEOUT after {timeout}s: {script}")
        return False


def env_for(srv):
    # WSL: by the Linux machine's address, as over a real network (by 127.0.0.1 the WSL relay answers, and the
    # media the server sends back to the client's address stays inside Linux)
    host = lan_ip() if WSL["on"] else "127.0.0.1"
    return {"PRACTICAL_BASE": f"http://{host}:{srv.port}", "PRACTICAL_BIN": srv.bin}


def stop_test(base, a):
    """T7.2: Ctrl+C (CTRL_BREAK on Windows) with a camera session and a preparation running: the server
    ends in seconds; started again, the camera is free and nothing stays "preparing"."""
    import signal
    sys.path.insert(0, HERE)
    srv = Server(base, "stop", a.bin, a.web, {"port": 1237})
    srv.start(group=True)
    b = f"http://127.0.0.1:{srv.port}"
    def j(method, path, body=None, ctype="application/json"):
        r = urllib.request.Request(b + path, data=body, method=method, headers={"Content-Type": ctype} if body is not None else {})
        try:
            with urllib.request.urlopen(r, timeout=300) as x: return json.loads(x.read() or b"{}")
        except Exception as ex: return {"error": str(ex)}
    cam = j("POST", "/api/start/camera", b"{}")
    s = j("POST", "/api/realtime/session", cam.get("session", {}).get("body", "camera=").encode(), "text/plain")
    with open(os.path.join(a.media, "b.mp4"), "rb") as f:
        r = urllib.request.Request(b + "/api/start/file", data=f.read(), method="POST",
                                   headers={"Content-Type": "application/octet-stream", "X-File-Name": "b.mp4"})
        up = json.loads(urllib.request.urlopen(r, timeout=300).read())
    log(f"   camera session {s.get('id')}, preparation of {up.get('id')}: {up.get('state')}")
    time.sleep(2)
    t0 = time.time()
    if WSL["on"]: srv.signal_linux("INT")
    else: srv.proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
    try:
        srv.proc.wait(20); took = time.time() - t0
    except subprocess.TimeoutExpired:
        took = None; srv.proc.kill()
    results = [took is not None and took < 10]
    log(f"{'OK  ' if results[0] else 'FAIL'} 1 Ctrl+C ends the server in seconds ({took if took is None else round(took, 1)} s)")
    srv.proc = None
    srv.start()
    cam2 = j("POST", "/api/start/camera", b"{}")
    s2 = j("POST", "/api/realtime/session", cam2.get("session", {}).get("body", "camera=").encode(), "text/plain")
    results.append(bool(s2.get("ok")))
    log(f"{'OK  ' if results[-1] else 'FAIL'} 2 started again, the camera opens (not held) {s2.get('error', '')}")
    if s2.get("id"): j("POST", f"/api/realtime/close/{s2['id']}", b"", "text/plain")
    st = j("GET", f"/api/start/state/{up.get('id')}")
    results.append(st.get("state") != "preparing" or bool(st.get("progress")))
    log(f"{'OK  ' if results[-1] else 'FAIL'} 3 the interrupted preparation is not left 'preparing' without a job ({st.get('state')})")
    srv.stop()
    log(f"RESULT: {sum(results)}/{len(results)}")
    return all(results)


def disk_test(base, a):
    """t15: a server with its own temporary folder (a stopped server's upload left in it) and the
    test hooks; then a server with a 1 MB library limit and an old library."""
    out = {}
    srv = Server(base, "disk", a.bin, a.web, {"port": 1234})
    temp = os.path.join(srv.dir, "temp")
    os.makedirs(temp, exist_ok=True)
    with open(os.path.join(temp, "appsrv_2147480000_3.body"), "wb") as f:
        f.write(b"x" * 100000)
    tv = linpath(temp) if WSL["on"] else temp
    srv.start(env={"APPSERVER_TEST_HOOKS": "1", "TMP": tv, "TEMP": tv, "TMPDIR": tv})
    media = os.path.join(a.media, "a.mp4")
    out["t15 full"] = run("t15_disk.py", ["full", temp, media, linpath(media) if WSL["on"] else media], env_for(srv))
    srv.stop()
    lim = Server(base, "limit", a.bin, a.web, {"port": 1234, "libraryMaxMB": 1})
    hls = os.path.join(lim.web, "hls")
    for name, age in (("old-1", 3 * 86400), ("old-2", 2 * 86400), ("recent", 0)):
        os.makedirs(os.path.join(hls, name), exist_ok=True)
        p = os.path.join(hls, name, "segment.m4s")
        with open(p, "wb") as f:
            f.write(b"x" * 600 * 1024)
        if age:
            t = time.time() - age
            os.utime(p, (t, t))
    lim.start()
    out["t15 limit"] = run("t15_disk.py", ["limit", hls], env_for(lim))
    lim.stop()
    return out


def process_alive(pid):
    """A process of the server's machine (Windows, or Linux in WSL)."""
    if WSL["on"]:
        return wsl("ps", "-o", "stat=", "-p", str(pid)).stdout.strip()[:1] not in ("", "Z")
    if os.name == "nt":
        out = subprocess.run(["tasklist", "/FI", f"PID eq {pid}", "/NH"], capture_output=True, text=True).stdout
        return "appserver-media" in out
    return os.path.isdir(f"/proc/{pid}")


def media_pid(srv):
    """The last media process the server says it started."""
    with open(srv.log, encoding="utf-8", errors="replace") as f:
        found = re.findall(r"media process up \(pid (\d+)", f.read())
    return int(found[-1]) if found else 0


def isolation_test(base, a):
    """t16: the media process fails while the server works; the server is killed; one process only."""
    out = {}
    def others():
        oth = Server(base, "others", a.bin, a.web, {"port": 1234, "mediaStallMs": 3000})
        oth.start(env={"APPSERVER_TEST_HOOKS": "1", **({} if a.camera else {"APPSERVERTESTER_CAMERA": "raw"})})
        out["t16 others"] = run("t16_isolation.py", ["others", oth.log, os.path.join(a.media, "a.mp4")], env_for(oth), timeout=240)
        oth.stop()
    def sessions():
        ses = Server(base, "sessions", a.bin, a.web, {"port": 1234, "mediaStallMs": 3000})
        ses.start(env={"APPSERVER_TEST_HOOKS": "1", **({} if a.camera else {"APPSERVERTESTER_CAMERA": "raw"})})
        out["t16 sessions"] = run("t16_isolation.py", ["sessions", ses.log, os.path.join(a.media, "a.mp4")], env_for(ses), timeout=240)
        ses.stop()
    def recording():
        rec = Server(base, "recording", a.bin, a.web, {"port": 1234, "mediaStallMs": 3000})
        rec.start(env={"APPSERVER_TEST_HOOKS": "1"})
        out["t16 recording"] = run("t16_isolation.py", ["recording", rec.log], env_for(rec), timeout=120)
        rec.stop()
    def files():
        fil = Server(base, "files", a.bin, a.web, {"port": 1234, "mediaStallMs": 3000})
        fil.start(env={"APPSERVER_TEST_HOOKS": "1"})
        out["t16 files"] = run("t16_isolation.py", ["files", fil.log, *(os.path.join(a.media, n) for n in ("a.mp4", "b.mp4", "c.mp4"))], env_for(fil), timeout=200)
        fil.stop()
    def single():
        one = Server(base, "one-process", a.bin, a.web, {"port": 1234, "mediaProcess": False})
        one.start()
        out["t16 single"] = run("t16_isolation.py", ["single", one.log], env_for(one))
        one.stop()
    if a.part:
        {"single": single, "others": others, "sessions": sessions, "recording": recording, "files": files}[a.part]()
        return out
    srv = Server(base, "isolation", a.bin, a.web, {"port": 1234, "mediaStallMs": 3000})
    srv.start(env={"APPSERVER_TEST_HOOKS": "1"})
    out["t16 process"] = run("t16_isolation.py", ["process", srv.log], env_for(srv))
    pid = media_pid(srv)
    before = pid and process_alive(pid)
    if WSL["on"]: srv.signal_linux("KILL")
    else: srv.proc.kill()
    srv.proc.wait(15); srv.proc = None
    end = time.time() + 3
    while time.time() < end and process_alive(pid): time.sleep(0.2)
    results = [bool(before) and not process_alive(pid)]
    log(f"{'OK  ' if results[0] else 'FAIL'} 1 server killed: the media process {pid} went with it")
    try: srv.start(timeout=15); results.append(True)
    except RuntimeError as e: log(str(e)); results.append(False)
    log(f"{'OK  ' if results[1] else 'FAIL'} 2 the port is free: the server starts again at once")
    srv.stop()
    out["t16 killed"] = all(results)
    log(f"RESULT: {sum(results)}/{len(results)}")
    # another server: the wait before each restart grows with the failures, and the first ones are what a session sees
    sessions()
    recording()
    files()
    others()
    single()
    return out


def modules_of(pid):
    """The codec modules a process has loaded."""
    if WSL["on"]: text = wsl("cat", f"/proc/{pid}/maps").stdout
    else: text = subprocess.run(["tasklist", "/M", "/FI", f"PID eq {pid}", "/FO", "LIST"], capture_output=True, text=True).stdout
    return sorted(set(re.findall(r"codec_\w+?(?=_plugin|\.so)", text)))


def codecs_test(base, a):
    """t17: a server that starts without the VP9 codec, which is copied, removed and put back while it runs."""
    srv = Server(base, "codecs", a.bin, a.web, {"port": 1234})
    store = os.path.join(srv.dir, "vp9")
    os.makedirs(store, exist_ok=True)
    for f in os.listdir(srv.bin):
        if "codec_vp9" in f: shutil.move(os.path.join(srv.bin, f), store)
    srv.start(env={} if a.camera else {"APPSERVERTESTER_CAMERA": "raw"})
    out = {"t17": run("t17_codecs.py", [srv.bin, store, os.path.join(a.media, "a.mp4"), os.path.join(a.media, "vp9.webm")], env_for(srv), timeout=300)}
    if not SINGLE["on"]:
        if WSL["on"]: pid = wsl("pgrep", "-x", "-f", linpath(srv.bin) + "/appservertester").stdout.split()[:1]
        else: pid = [srv.proc.pid]
        mine, media = (modules_of(pid[0]) if pid else ["?"]), modules_of(media_pid(srv))
        out["t17 files"] = not mine and bool(media)
        log(f"{'OK  ' if out['t17 files'] else 'FAIL'} the codecs are loaded by the media process only: server {mine}, media {media}")
    srv.stop()
    return out


def memory_test(base, a):
    """t18: short windows, and a module that is not a codec in the place of the VP9 one."""
    srv = Server(base, "memory", a.bin, a.web, {"port": 1234})
    linux = WSL["on"] or os.name != "nt"
    intruder = os.path.join(os.path.dirname(WSL["exe"]) if WSL["on"] else a.bin, "libmod_duplicate.so" if linux else os.path.join("tests", "mod_duplicate.dll"))
    place = None
    for f in os.listdir(srv.bin):
        if "codec_vp9" in f and f.endswith((".so", ".dll")) and f.endswith(".so") == linux:
            place = os.path.join(srv.bin, f)
            os.remove(place)
    if not place or not os.path.isfile(intruder):
        log(f"FAIL t18 needs the VP9 codec and {intruder}")
        return {"t18": False}
    srv.start(env={"APPSERVER_TEST_HOOKS": "1", "APPSERVER_TEST_WATCH_S": "6"})
    ok = run("t18_memory.py", [intruder, place, os.path.join(a.media, "a.mp4")], env_for(srv), timeout=400)
    srv.stop()
    return {"t18": ok}


def minimal_test(base, a):
    """test/minimal_server in an empty folder: it makes its own folders. Open, then with login."""
    srv = Server(base, "minimal", a.bin, a.web, {"port": 1238}, empty_web=True)
    name = "minimal_server.exe" if os.name == "nt" and not WSL["on"] else "minimal_server"
    folder = os.path.dirname(WSL["exe"]) if WSL["on"] else a.bin
    shutil.copy2(os.path.join(folder, name), srv.bin)
    exe = os.path.join(srv.bin, name)
    if SINGLE["on"]:           # it has no option for this: without the executable it does everything itself
        for f in (MEDIA_EXE, "appserver-media"):
            if os.path.isfile(os.path.join(srv.bin, f)):
                os.remove(os.path.join(srv.bin, f))
    out = {}
    for mode in ("open", "login"):
        env = {"MINIMAL_LOGIN": "1"} if mode == "login" else {}
        with open(srv.log, "a", encoding="utf-8") as log_file:
            if WSL["on"]:
                cmd = ["wsl", "-d", WSL["distro"], "--cd", linpath(srv.bin), "--", "env", *[f"{k}={v}" for k, v in env.items()], linpath(exe), "1238"]
                p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log_file, stderr=subprocess.STDOUT)
            else:
                p = subprocess.Popen([exe, "1238"], cwd=base, env={**os.environ, **env}, stdout=log_file, stderr=subprocess.STDOUT)
        for _ in range(60):
            try:
                urllib.request.urlopen("http://127.0.0.1:1238/api/auth/status", timeout=2); break
            except Exception:
                time.sleep(0.5)
        media = os.path.join(a.media, "a.mp4")
        # by 127.0.0.1 also in WSL: creating the first user is only for the machine itself
        out[f"t14 {mode}"] = run("t14_minimal.py", [mode, linpath(media) if WSL["on"] else media], {"PRACTICAL_BASE": "http://127.0.0.1:1238", "PRACTICAL_BIN": srv.bin})
        if WSL["on"]:
            wsl("pkill", "-TERM", "-f", "^" + linpath(exe))
            try: p.wait(20)
            except subprocess.TimeoutExpired: wsl("pkill", "-KILL", "-f", "^" + linpath(exe))
        else:
            p.terminate(); p.wait(15)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--media", required=True, help="folder with a.mp4, b.mp4, c.mp4, bad.mp4 and vp9.webm (t17: a few seconds of VP9)")
    ap.add_argument("--bin", default=os.path.join(ROOT, "x64", "Release"))
    ap.add_argument("--web", default=os.path.join(ROOT, "test", "appservertester", "web"))
    ap.add_argument("--only", default="t1,t2,t3,t4,t5,t6,t7,t8,t9,t10,t11,t12,t13,t14,t15,t16,t17,t18")
    ap.add_argument("--camera", default="", choices=["", "raw", "h264"], help="simulated camera in every server")
    ap.add_argument("--keep", action="store_true", help="keep the temporary folder")
    ap.add_argument("--part", default="", help="only this part of t16: others, sessions, recording, files, single")
    ap.add_argument("--single", action="store_true", help="no media process: everything inside the server (not for t16)")
    ap.add_argument("--wsl", default="", help="Linux appservertester (a Windows path to the file): run the server in WSL")
    a = ap.parse_args()
    CAMERA["kind"] = a.camera
    SINGLE["on"] = a.single
    if a.wsl:
        WSL.update(on=True, exe=a.wsl)
        log(f"server: Linux build {a.wsl} in WSL ({WSL['distro']}); tests, Chrome and clients on Windows")
    only = set(a.only.split(","))
    if a.single:
        only.discard("t16")
        log("one process: mediaProcess off")
    base = tempfile.mkdtemp(prefix="appserver-practical-")
    log(f"isolated servers in {base}")
    ok = {}
    main_srv = Server(base, "main", a.bin, a.web, {"port": 1234})
    try:
        if "t2" in only:
            users = Server(base, "users", a.bin, a.web, {"port": 1234, "publicAccess": False})
            store = os.path.join(users.bin, "appservertester-users.json")
            users.start(); ok["t2 closed"] = run("t2_users.py", ["closed", lan_ip(), store], seen_as()); users.stop()
            users.start(); ok["t2 reopen"] = run("t2_users.py", ["reopen", lan_ip(), store]); users.stop()
            pub = Server(base, "public", a.bin, a.web, {"port": 1234})
            shutil.copy(store, os.path.join(pub.bin, "appservertester-users.json"))   # the same users, public access on
            pub.start(); ok["t2 public"] = run("t2_users.py", ["public", lan_ip(), store]); pub.stop()
        if only & {"t1", "t3", "t4", "t5"}:
            main_srv.start()
            hls = os.path.join(main_srv.web, "hls")
            if "t1" in only: ok["t1"] = run("t1_file.py", [a.media, main_srv.log], env_for(main_srv))
            if "t3" in only: ok["t3"] = run("t3_camera.py", [hls], env_for(main_srv))
            if "t4" in only:
                ok["t4"] = run("t4_direct.py", [], env_for(main_srv))
            if "t5" in only: ok["t5"] = run("t5_room.py", [], env_for(main_srv))
            main_srv.stop()
            if "t4" in only:
                off = Server(base, "direct-off", a.bin, a.web, {"port": 1235, "directPort": 0})
                empty = Server(base, "direct-empty", a.bin, a.web, {"port": 1236, "directPort": 5441}, empty_web=True)
                off.start(); empty.start()
                ok["t4 off"] = run("t4_direct.py", [env_for(off)["PRACTICAL_BASE"], "off"], env_for(off))
                ok["t4 empty"] = run("t4_direct.py", [env_for(empty)["PRACTICAL_BASE"], "empty"], env_for(empty))
                off.stop(); empty.stop()
                detail = Server(base, "direct-detail", a.bin, a.web, {"port": 1235, "directPort": 5441}, empty_web=True)
                detail.start(env={"APPSERVERTESTER_CAMERA": "detail", "REALTIME_VIDEO_ACCELERATION": "sw"})
                ok["t4 detail"] = run("t4_direct.py", [env_for(detail)["PRACTICAL_BASE"], "detail"], env_for(detail))
                detail.stop()
        new = only & {"t6", "t7", "t10"}
        if new:
            srv = Server(base, "stream", a.bin, a.web, {"port": 1234})
            srv.start()
            if "t6" in only: ok["t6"] = run("t6_stream.py", [a.media], {**env_for(srv), "PRACTICAL_SERVER_MEDIA": linpath(a.media) if WSL["on"] else a.media})
            if "t7" in only: ok["t7"] = run("t7_native.py", [a.media], env_for(srv))
            if "t10" in only: ok["t10"] = run("t10_ai.py", [], env_for(srv))
            srv.stop()
        if only & {"t8", "t9"}:
            hooks = Server(base, "hooks", a.bin, a.web, {"port": 1234})
            # a log already at the rotation size: the first line of the server rotates it (T9.1)
            with open(os.path.join(hooks.bin, "appserver.log"), "wb") as f:
                f.write(b"2026-01-01 00:00:00.000 INFO  [fill] #0 filler\n" * (8 * 1024 * 1024 // 47 + 4000))
            hooks.start(env={"APPSERVER_TEST_HOOKS": "1"})
            if "t8" in only: ok["t8"] = run("t8_log.py", [hooks.bin, a.media], env_for(hooks))
            if "t9" in only: ok["t9"] = run("t9_recover.py", [], env_for(hooks))
            hooks.stop()
        if "t12" in only:
            srv = Server(base, "defaults", a.bin, a.web, {"port": 1234})
            srv.start(); ok["t12 auto"] = run("t12_defaults.py", ["auto"], env_for(srv)); srv.stop()
            srv.start(env={"APPSERVERTESTER_CAMERA": "raw", "REALTIME_VIDEO_SIZE": "640x480", "REALTIME_VIDEO_BITRATE": "900000"})
            ok["t12 tuned"] = run("t12_defaults.py", ["tuned"], env_for(srv)); srv.stop()
        if "t13" in only:
            srv = Server(base, "forward", a.bin, a.web, {"port": 1234})
            srv.start(env={"APPSERVERTESTER_CAMERA": "h264", "REALTIME_VIDEO_FORWARD": "1"})
            ok["t13"] = run("t13_forward.py", [], env_for(srv)); srv.stop()
        if "t14" in only:
            ok.update(minimal_test(base, a))
        if "t15" in only:
            ok.update(disk_test(base, a))
        if "t16" in only:
            ok.update(isolation_test(base, a))
        if "t17" in only:
            ok.update(codecs_test(base, a))
        if "t18" in only and not a.single:
            ok.update(memory_test(base, a))
        if "t11" in only:
            ok["t11"] = stop_test(base, a)
    finally:
        main_srv.stop()
        if not a.keep:
            shutil.rmtree(base, ignore_errors=True)
    log("summary: " + ", ".join(f"{k} {'OK' if v else 'FAIL'}" for k, v in ok.items()))
    sys.exit(0 if ok and all(ok.values()) else 1)


if __name__ == "__main__":
    main()
