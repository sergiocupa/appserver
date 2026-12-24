"""The media process (docs/plano-isolamento-midia.html): it fails and the server goes on. Started by
run.py:
    t16_isolation.py process <server log>    test hooks on, "mediaStallMs": 3000
    t16_isolation.py sessions <server log> <video.mp4>    the same server, with a camera: a file and the
                                             camera by WebRTC in one page, and the failures in the middle
    t16_isolation.py recording <server log>  the browser's camera being recorded, and the process falls
    t16_isolation.py files <server log> <a.mp4> <b.mp4> <c.mp4>    preparations in DASH with the failures in
                                             the middle, files that bring the process down, a driver that hangs
    t16_isolation.py others <server log> <a.mp4>    with a camera: a room, the native client, the AI's images
                                             and live HLS, and the failures in the middle
    t16_isolation.py single <server log>     "mediaProcess": false"""
import json, os, re, struct, sys, threading, time
from common import _upload, browser, check, direct_client, finish, http, play, upload, wait

MODE = sys.argv[1]


def ups():
    return [int(m.group(1)) for l in lines() for m in [re.search(r"media process up \(pid (\d+)", l)] if m]


def lines():
    """The server's output (the ring of /api/health/log is short: the questions of the test fill it)."""
    with open(sys.argv[2], encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


def fail(kind, seconds):
    """Provokes the failure and measures the server meanwhile: (new pid, time to come back, slowest answer, errors)."""
    n = len(ups())
    slow, errors, done = [0.0], [0], threading.Event()

    def probe():
        while not done.is_set():
            t = time.time()
            try:
                if http("GET", "/api/media/disk", timeout=5)[0] != 200: errors[0] += 1
            except Exception:
                errors[0] += 1
            slow[0] = max(slow[0], time.time() - t)
            time.sleep(0.05)

    th = threading.Thread(target=probe); th.start()
    t0 = time.time()
    http("POST", f"/api/health/fault/media-{kind}/2", "")
    back = wait(lambda: len(ups()) > n, seconds, 0.1)
    took = time.time() - t0
    done.set(); th.join()
    return (ups()[-1] if back else 0), took, slow[0], errors[0]


if MODE == "process":
    check("1 the media process starts with the server", wait(lambda: ups(), 20), str(ups()))
    check("2 its own log arrives in the server's log, with its pid", any(f"[media pid={ups()[-1]}] ready" in l for l in lines()))
    pids = ups()[-1:]
    for i, (kind, limit, cause) in enumerate((("crash", 10, "crashed"), ("exit", 10, "code 3"), ("hang", 20, "stopped answering"))):
        pid, took, slow, errors = fail(kind, limit)
        check(f"{3 + i * 2} {kind}: another process takes its place", pid and pid not in pids, f"pid {pid} after {took:.1f} s")
        check(f"{4 + i * 2} {kind}: the server answered all the time and the log says the cause", errors == 0 and slow < 2 and any("media process" in l and cause in l for l in lines()),
              f"{errors} errors, slowest answer {slow * 1000:.0f} ms")
        pids.append(pid)
        time.sleep(2.2)      # the hook's 2 s are over
elif MODE == "sessions":
    def winpath(p):                             # the server may be the Linux one
        return p[5].upper() + ":" + p[6:] if p.startswith("/mnt/") else p

    def fallen(path):
        """The exception of a minidump: (its code, the module of its address, whether that thread is in the dump)."""
        b = open(path, "rb").read()
        if b[:4] != b"MDMP": return None
        n, at = struct.unpack_from("<II", b, 8)
        dirs = {t: rva for t, _, rva in (struct.unpack_from("<III", b, at + 12 * i) for i in range(n))}
        threads = [struct.unpack_from("<I", b, dirs[3] + 4 + 48 * i)[0] for i in range(struct.unpack_from("<I", b, dirs[3])[0])]
        if 6 not in dirs: return 0, "", len(threads) > 1
        tid, code, addr = struct.unpack_from("<I", b, dirs[6])[0], struct.unpack_from("<I", b, dirs[6] + 8)[0], struct.unpack_from("<Q", b, dirs[6] + 24)[0]
        for i in range(struct.unpack_from("<I", b, dirs[4])[0]):
            base, size, _, _, name = struct.unpack_from("<QIIII", b, dirs[4] + 4 + 108 * i)
            if base <= addr < base + size:
                k = struct.unpack_from("<I", b, name)[0]
                return code, b[name + 4:name + 4 + k].decode("utf-16-le").split("\\")[-1], tid in threads
        return code, "?", tid in threads

    def incident(kind, what, n_sessions):
        j = http("GET", "/api/media/incidents")[1]
        x = j["incidents"][0]
        ok = x["kind"] == what and x["log"] and [s["result"] for s in x["sessions"]] == ["back"] * n_sessions and all(s.get("source") and s.get("codec") for s in x["sessions"])
        check(f"{kind}: the incident says the cause, the sessions, and that they came back", ok, f"{x['id']}: {x['cause']}; " + ", ".join(f"{s['session']} {s['work']} {s.get('encoder', '')} {s['result']} {s.get('afterMs')} ms" for s in x["sessions"]))
        folder = winpath(j["folder"])
        there = os.path.exists(os.path.join(folder, x["id"] + ".json"))
        if "dump" in x:
            d = fallen(os.path.join(folder, x["dump"]))
            good = d and d[2] and (kind != "crash" or d[:2] == (0xC0000005, "appserver-media.exe")) and (kind != "crash" or any("media_main.c" in l for l in x["stack"]))
            text = f"{d}, {os.path.getsize(os.path.join(folder, x['dump'])) // 1024} KB"
        else:
            good = any("appserver-media" in l for l in x["stack"])
            text = f"{len(x['stack'])} lines"
        check(f"{kind}: the files, with the stack of what fell", there and good, f"{text}; {x['stack'][:3]}")
        h = http("GET", "/api/health")[1]["media"]
        check(f"{kind}: /api/health shows it", h["state"] == "up" and h["pid"] == ups()[-1] and h["rssBytes"] > 1e6 and h["lastIncident"]["id"] == x["id"] and h["lastIncident"]["back"] == n_sessions, str(h)[:330])
        check(f"{kind}: and one line of the log", sum("ERROR" in l and x["id"] in l for l in lines()) == 1)

    # each 50 ms: the frames decoded so far; keeps the longest time without a new one
    WATCH = r"""(() => { window.__w = window.__keep.map(p => ({ n: 0, at: performance.now(), gap: 0, ssrc: 0, grew: 0 }));
      window.__events = [];
      window.__keep.forEach((p, i) => p.addEventListener('state', e => window.__events.push([i, e.detail.state])));
      setInterval(async () => { for (let i = 0; i < window.__keep.length; i++) { const pc = window.__keep[i]._pc, w = window.__w[i];
        (await pc.getStats()).forEach(s => { if (s.type !== 'inbound-rtp' || s.kind !== 'video') return;
          const t = performance.now(); if (s.framesDecoded > w.n) { w.gap = Math.max(w.gap, t - w.at); w.grew += s.framesDecoded - w.n; w.n = s.framesDecoded; w.at = t; }
          w.ssrc = s.ssrc; w.state = pc.connectionState; w.pc = pc.__id = pc.__id || Math.random(); }); } }, 50); return 1; })()"""
    RESET = "(() => { window.__events.length = 0; for (const w of window.__w) { w.gap = 0; w.grew = 0; w.at = performance.now(); } return 1; })()"
    READ = "JSON.stringify({ w: window.__w, e: window.__events })"

    def seen(nav): return json.loads(nav.cdp.js(READ))

    def states(): return [s for s in (http("GET", f"/api/realtime/state/{i}")[1] for i in range(1, 12)) if s.get("ok")]

    vid = upload(sys.argv[3])[1].get("id")
    with browser() as nav:
        nav.cdp.js("window.__keep = []; 1")
        for url, opts in ((f"file:{vid}", {"latency": "low"}), ("camera:", {})):
            p = play(nav, url, hold=2, opts=opts, close=False)
            nav.cdp.js("window.__keep.push(window.__player); 1")
            check(f"playing {url[:6]}: WebRTC, frames arriving", p["plan"] and p["plan"]["protocol"] == "webrtc" and p["framesGrew"] > 10, f"{p['framesGrew']} frames; {p['errors']}")
        nav.cdp.js(WATCH)
        time.sleep(1.5)
        first, ids = seen(nav)["w"], sorted(s["id"] for s in states())
        # limit: how long the picture may stop. hang is only known after mediaStallMs (3 s), stall after 3 s too
        for kind, limit, who in (("crash", 5, (0, 1)), ("hang", 9, (0, 1)), ("stall", 7, (1,))):
            pid, before = ups()[-1], {s["id"]: s["mediaRecoveries"] for s in states()}
            nav.cdp.js(RESET)
            http("POST", f"/api/health/fault/media-{kind}/2", "")
            back = wait(lambda: all(s["mediaRecoveries"] > before[s["id"]] and s["media"] == "ok" for s in [states()[i] for i in who]), 20, 0.2)
            time.sleep(4)                                       # plays on; the page asks for the state each 2 s
            r, now = seen(nav), states()
            w = r["w"]
            check(f"{kind}: the video came back in every session", back and all(w[i]["grew"] > 60 for i in (0, 1)), f"frames since: {[x['grew'] for x in w]}")
            check(f"{kind}: the picture stopped for less than {limit} s", all(x["gap"] < limit * 1000 for x in w), f"longest: {[round(x['gap'] / 1000, 2) for x in w]} s")
            check(f"{kind}: the same connections, without another negotiation", sorted(s["id"] for s in now) == ids and all(
                  x["ssrc"] == y["ssrc"] and x["pc"] == y["pc"] and x["state"] == "connected" for x, y in zip(w, first)), f"sessions {[s['id'] for s in now]}")
            incident(kind, "session" if kind == "stall" else kind, len(who))
            if kind == "hang":     # the page asks each 2 s: the other two come back before it would notice
                # a return shorter than the page's 2 s between questions may go by without a notice
                told = [[e[1] for e in r["e"] if e[0] == i] for i in who]
                check(f"{kind}: the page said it was recovering, and then playing", all(t == ["recovering", "playing"] or (not t and w[i]["gap"] < 3500) for i, t in zip(who, told)), str(r["e"]))
            if kind == "stall":
                check("stall: only the stuck session was touched", ups()[-1] == pid and now[0]["mediaRecoveries"] == before[now[0]["id"]] and w[0]["gap"] < 1000, f"process {pid}; the other stopped for {w[0]['gap']:.0f} ms")
        nav.cdp.js("(async () => { for (const p of window.__keep) await p.close(); return 1; })()", wait_for=True)
        check("closing the page's players frees every session", wait(lambda: http("GET", "/api/realtime/state")[1].get("sessions") == 0, 10, 0.2))
    log = lines()
    check("the log tells it: the cause, the source stuck, the video back", all(any(t in l for l in log) for t in ("crashed", "stopped answering", "stuck: no sign of life", "the video is back on the same connection")))
elif MODE == "recording":
    def state(i): return http("GET", f"/api/realtime/state/{i}")[1]

    with browser() as nav:
        o = play(nav, "browser:", hold=4, opts={"record": True}, close=False)
        sid = nav.cdp.js("window.__player._session ? String(window.__player._session.id) : ''")
        nav.cdp.js("window.__first = window.__player._pc; window.__events = []; window.__player.addEventListener('state', e => window.__events.push(e.detail.state)); 1")
        a = state(sid).get("recording", {})
        name = a.get("name", "")
        check("the browser's camera is being recorded", a.get("recorded", 0) > 30 and a.get("interruptions") == 0, f"session {sid}, {name}: {a.get('recorded')} frames; {o['errors']}")
        # the page asks for a fixed resolution: here it is changed on purpose, before and after a fall
        SIZE = """(async () => { const s = window.__player._pc.getSenders().find(x => x.track && x.track.kind === 'video'), q = s.getParameters();
          q.encodings[0].scaleResolutionDownBy = %d; await s.setParameters(q); return 1; })()"""
        def resize(by, what):
            b = state(sid)["recording"]
            nav.cdp.js(SIZE % by, wait_for=True)
            n = wait(lambda: (lambda g: g if g["parameterChanges"] > b["parameterChanges"] and g["width"] != b["width"] and g["recorded"] > b["recorded"] + 60 else None)(state(sid)["recording"]), 12, 0.2) or state(sid)["recording"]
            check(f"{what}: another resolution goes on in another file, with nothing dropped", n["width"] != b["width"] and n["recorded"] > b["recorded"] + 60 and n["afterStop"] == 0 and not n["stoppedByParameters"] and len(n.get("files", [])) > len(b.get("files", [1])),
                  f"{b['width']}x{b['height']} -> {n['width']}x{n['height']}, {n['recorded']} of {n['received']} frames, {n.get('files')}")
        check("the page keeps the resolution of the recording", a.get("parameterChanges") == 0, f"{a.get('width')}x{a.get('height')}, {a.get('parameterChanges')} change(s)")
        resize(2, "recording")
        for k, (kind, limit) in enumerate((("crash", 5), ("hang", 9)), 1):
            before = state(sid)["recording"]
            t = time.time()
            http("POST", f"/api/health/fault/media-{kind}/2", "")
            b = wait(lambda: (lambda s: s if s["recording"].get("interruptions") == k and s["media"] == "ok" and s["recording"]["recorded"] > before["recorded"] + 20 else None)(state(sid)), 20, 0.1) or {}
            took = time.time() - t
            g = b.get("recording", {})
            check(f"{kind}: the recording goes on in another part, in less than {limit} s", b and took < limit, f"{took:.1f} s; {g.get('interruptions')} interruption(s), {g.get('framesLost')} frames lost")
            check(f"{kind}: what it had was published", g.get("recoveredParts", 0) >= k and len(g.get("files", [])) > len(before.get("files", [1])), f"{g.get('recoveredParts')} part(s), {g.get('recoveredMs')} ms, {g.get('files')}")
            time.sleep(4)
            resize(1 if kind == "crash" else 2, f"after the {kind}")
        check("the same connection all the time", nav.cdp.js("window.__player._pc === window.__first && window.__first.connectionState === 'connected'") and state(sid).get("ok"), f"session {sid}")
        ev = json.loads(nav.cdp.js("JSON.stringify(window.__events)"))
        check("each time the page was told, it was told of the return too", ev == ["recovering", "sending"] * (len(ev) // 2), str(ev))
        nav.cdp.js("(async () => { await window.__player.close(); return 1; })()", wait_for=True)
        done = wait(lambda: next((r for r in http("GET", "/api/realtime/state")[1].get("recordings", []) if r["name"] == name), None), 15, 0.2) or {}
        check("closed: published, a file for each fall and each resolution", done.get("published") and len(done.get("files", [])) == 6 and done.get("audioRecorded", 0) > 300, f"{done.get('files')}, {done.get('recorded')} frames, {done.get('audioRecorded')} of audio")
        for f in done.get("files", []):
            # a recording opens by its name in the realtime route
            n = nav.cdp.js("""(async () => { const { StreamPlayer } = await import('/components/stream/stream-player.js');
              const v = document.createElement('video'); v.muted = v.autoplay = v.playsInline = true; document.body.appendChild(v);
              const r = await new StreamPlayer().realtimeSession('video=%s', v, { send: false });
              await new Promise(z => setTimeout(z, 2000));
              let n = 0; (await r.pc.getStats()).forEach(s => { if (s.type === 'inbound-rtp' && s.kind === 'video') n = s.framesDecoded; });
              r.pc.close(); await fetch('/api/realtime/close/' + r.session.id, { method: 'POST', body: '' }); v.remove(); return n; })()""" % f, wait_for=True)
            check(f"{f} plays", n > 15, f"{n} frames in 2 s")

        # closing the page right after a fall: the next process publishes it
        play(nav, "browser:", hold=3, opts={"record": True}, close=False)
        sid = nav.cdp.js("window.__player._session ? String(window.__player._session.id) : ''")
        name = state(sid)["recording"]["name"]
        http("POST", "/api/health/fault/media-crash/2", "")
        wait(lambda: state(sid).get("media") == "recovering", 3, 0.02)
        nav.cdp.js("(async () => { await window.__player.close(); return 1; })()", wait_for=True)
        done = wait(lambda: next((r for r in http("GET", "/api/realtime/state")[1].get("recordings", []) if r["name"] == name), None), 20, 0.2) or {}
        check("closed during the fall: published by the next process", done.get("published") and done.get("recoveredParts", 0) >= 1, f"{done.get('files')}, {done.get('recoveredMs')} ms")
        check("no session left", wait(lambda: http("GET", "/api/realtime/state")[1].get("sessions") == 0, 10, 0.2))
    log = lines()
    check("the log tells it", all(any(t in l for l in log) for t in ("recording stopped", "what it had was published", "goes on in another part")))
elif MODE == "files":
    def state(i): return http("GET", f"/api/start/state/{i}")[1]

    def trapped(path, when):
        """The file with a box at the end that brings the process down (media_job_task.c, test hooks)."""
        t = f"appserver-test-crash-{when}".encode()
        with open(path, "rb") as f: data = f.read()
        return data + struct.pack(">I4s", 8 + 100, b"free") + bytes(100 - len(t)) + t

    a, b, c = sys.argv[3:6]
    with browser() as nav:
        for path, kind in ((a, "crash"), (b, "hang")):
            n = len(ups())
            code, s = upload(path)
            sid = s.get("id")
            check(f"{kind}: the preparation starts", code == 200 and s.get("state") == "preparing", f"{code} {sid} {s.get('state')}")
            http("POST", f"/api/health/fault/media-{kind}/2", "")
            t = time.time()
            seen = state(sid).get("state")
            check(f"{kind}: another process takes the place", wait(lambda: len(ups()) > n, 15, 0.05), f"{seen}")
            if kind == "crash": seen = state(sid).get("state")
            s = wait(lambda: (lambda x: x if x.get("state") != "preparing" else None)(state(sid)), 90, 0.2) or {}
            # hung is the thread of the messages: a short preparation may still end before the process does
            over = any("fell during the preparation" in l and sid in l for l in lines())
            check(f"{kind}: it gets ready, \"preparing\" until then", seen == "preparing" and s.get("state") == "ready" and (over or kind == "hang"),
                  f"{seen} -> {s.get('state')} {time.time() - t:.1f} s after the failure, {'started over' if over else 'it had ended'}")
            o = play(nav, f"file:{sid}", hold=3)
            check(f"{kind}: it plays", o["framesGrew"] > 15 and not o["errors"], f"{o['framesGrew']} frames, {(o['plan'] or {}).get('protocol')}; {o['errors']}")

        # files that bring the process down each time, with a session in real time beside them
        live = play(nav, f"file:{sid}", hold=2, opts={"latency": "low"}, close=False)
        n = len(ups())
        code, s = _upload(trapped(c, "probe"), "probe.mp4")
        check("a file that kills the reading: refused, after two falls", code == 400 and s.get("next") == "select-file" and wait(lambda: len(ups()) == n + 2, 10, 0.1), f"{code} {s.get('message')}")
        code, s = _upload(trapped(c, "prepare"), "prepare.mp4")
        sid = s.get("id")
        s = wait(lambda: (lambda x: x if x.get("state") != "preparing" else None)(state(sid)), 60, 0.2) or {}
        check("a file that kills the preparation: ends in error, and says why", s.get("state") == "failed" and "processing fail" in s.get("detail", ""), f"{s.get('state')}: {s.get('detail')}")
        wait(lambda: len(ups()) >= n + 4, 20, 0.1)
        time.sleep(4)
        check("and is not tried again by itself", len(ups()) == n + 4 and state(sid).get("state") == "failed", f"{len(ups()) - n} restarts")
        x = json.loads(nav.cdp.js("(async () => { const p = window.__player, n = (await p.stats()).frames; await new Promise(z => setTimeout(z, 1500)); return JSON.stringify({ n: (await p.stats()).frames - n, c: p._pc && p._pc.connectionState }); })()", wait_for=True))
        check("the session in real time went through it all", x["n"] > 15 and x["c"] == "connected", str(x))
        nav.cdp.js("(async () => { await window.__player.close(); return 1; })()", wait_for=True)

    n = len(ups())
    code, s = _upload(bytes(i * 7 % 256 for i in range(200000)), "rubbish.mp4")
    check("a malformed file: refused without a fall", code == 400 and len(ups()) == n, f"{code} {s.get('message')}")
    code, d = http("GET", "/api/media/devices")
    check("the devices and the codecs are listed", code == 200 and d.get("captureAvailable") and any(e.get("selected") for e in d.get("encoders", [])), f"{len(d.get('devices', []))} device(s), {[(e['codec'], e['selected']) for e in d.get('encoders', [])]}")
    http("POST", "/api/health/fault/devices-hang/18", "")
    time.sleep(0.5)
    slow, stop = [0.0], threading.Event()

    def others():
        while not stop.is_set():
            t = time.time(); http("GET", "/api/media/disk", timeout=10); slow[0] = max(slow[0], time.time() - t); time.sleep(0.05)

    th = threading.Thread(target=others); th.start()
    t = time.time(); code, d = http("GET", "/api/media/devices"); first = time.time() - t
    t = time.time(); code2, s = http("POST", "/api/start/camera", {}); second = time.time() - t
    stop.set(); th.join()
    check("a driver that hangs: an answer within the limit, the next one at once", code == 200 and not d.get("captureAvailable") and first < 17 and code2 == 503 and second < 1,
          f"{first:.1f} s ({d.get('captureError')}), then {second * 1000:.0f} ms ({s.get('state')})")
    check("the other routes go on, and the process is not ended", slow[0] < 1 and len(ups()) == n, f"slowest {slow[0] * 1000:.0f} ms")
    check("when it answers again, the list is back", wait(lambda: http("GET", "/api/media/devices")[1].get("captureAvailable"), 10, 0.5))
elif MODE == "others":
    def fault(kind): http("POST", f"/api/health/fault/media-{kind}/2", "")

    vid = upload(sys.argv[3])[1].get("id")
    wait(lambda: http("GET", f"/api/start/state/{vid}")[1].get("state") == "ready", 60, 0.3)

    # ---- rooms: they do not depend on the process
    code, room = http("POST", "/api/start/room", {"name": "isolation"})
    PUBLISH = """(async () => { const wait = ms => new Promise(z => setTimeout(z, ms));
      for (let i = 0; i < 50 && !document.querySelector('start-box'); i++) await wait(100);
      const B = document.querySelector('start-box'), R = B.shadowRoot; R.getElementById('room').click();
      R.getElementById('room-name').value = 'isolation'; R.getElementById('room-create').click();
      for (let i = 0; i < 50 && !B.myroom; i++) await wait(100);
      R.getElementById('room-pub').click(); for (let i = 0; i < 150 && !B.pub; i++) await wait(100);
      return JSON.stringify({ pub: !!B.pub, link: R.getElementById('room-link').href }); })()"""
    LOOK = """(() => { const B = document.querySelector('start-box'); window.__g = { n: 0, at: 0, gap: 0, grew: 0, state: '' };
      setInterval(async () => { const v = B.viewPlayer, g = window.__g; if (!v || !v._pc) return; g.state = v._pc.connectionState;
        (await v._pc.getStats()).forEach(s => { if (s.type !== 'inbound-rtp' || s.kind !== 'video') return; const t = performance.now();
          if (s.framesDecoded > g.n) { if (g.at) g.gap = Math.max(g.gap, t - g.at); g.grew += s.framesDecoded - g.n; g.n = s.framesDecoded; g.at = t; } }); }, 50); return 1; })()"""
    if room.get("id"): http("POST", f"/api/start/room/{room['id']}/end", {"token": room["organizer"]["token"]})
    with browser() as org:
        o = json.loads(org.cdp.js(PUBLISH, wait_for=True))
        with browser(url=o["link"]) as view:
            time.sleep(1); view.cdp.js(LOOK)
            check("room: a viewer sees the organizer", o["pub"] and wait(lambda: json.loads(view.cdp.js("JSON.stringify(window.__g)"))["n"] > 30, 25, 0.3))
            for kind in ("crash", "hang"):
                view.cdp.js("window.__g.gap = 0; window.__g.grew = 0; 1")
                n = len(ups()); fault(kind)
                back = wait(lambda: len(ups()) > n, 20, 0.1); time.sleep(1.5)
                g = json.loads(view.cdp.js("JSON.stringify(window.__g)"))
                check(f"room, {kind}: the picture did not stop", back and g["gap"] < 1000 and g["grew"] > 30 and g["state"] == "connected", f"longest {g['gap']:.0f} ms, {g['grew']} frames")

    # ---- the native client (RTC direct), and the AI's images of the camera
    def ai_frame():
        c, b = http("GET", "/api/ai/frame/camera", raw=True)
        return struct.unpack("<Qq", b[4:20]) if c == 200 and b[:4] == b"AIF1" else (0, 0)

    def direct(source, kind):
        c, r = http("POST", "/api/start/direct", source)
        out = {}
        args = r["connect"]["command"].split()[1:]
        th = threading.Thread(target=lambda: out.update(direct_client(args, 21))); th.start()
        time.sleep(4)
        cam = source["source"] == "camera"
        if cam: ai_frame(); wait(ai_frame, 5, 0.2); time.sleep(0.5)
        first, n = ai_frame(), len(ups())
        t = time.time(); fault(kind)
        def there():
            if cam: ai_frame()                    # whoever reads keeps the images coming
            return [s for s in http("GET", "/api/direct")[1].get("sessions", []) if s.get("mediaRecoveries")]
        s = wait(there, 15, 0.1)          # up to 8 s of it are the wait before the fifth start in a row
        took = time.time() - t
        time.sleep(1.5); second = ai_frame()
        th.join()
        name = f"direct {source['source']}, {kind}"
        fps = s[0]["fps"] if s else 25
        # the client ran 21 s: about 2 to 12 of them without a picture
        check(f"{name}: the video comes back on the same connection", s and out.get("ok") and out.get("video", 0) > fps * (21 - took - 4), f"back in {took:.1f} s; {out.get('video')} frames at {fps}, {out.get('reason')}")
        check(f"{name}: every frame whole, with its object", not out.get("corrupted") and not out.get("wrong_object"), str({k: v for k, v in out.items() if not k.startswith("_")})[:240])
        if cam: check(f"{name}: the AI receives images again", first[0] and second[0] > first[0] + 10 and second[1] > first[1], f"frame {first[0]} -> {second[0]}")

    wait(lambda: len(ups()) and http("GET", "/api/start/direct")[1].get("state") == "ready", 10)
    direct({"source": "file", "video": vid}, "crash")
    direct({"source": "camera"}, "crash")
    direct({"source": "camera"}, "hang")
    check("direct: nothing left open", wait(lambda: not http("GET", "/api/direct")[1].get("sessions"), 10, 0.2))

    # ---- live HLS
    devs = http("GET", "/api/media/devices")[1].get("devices", [])
    dev = devs[0]["id"] if devs else ""
    sid = http("POST", "/api/session/create", {"name": "live"})[1].get("id")
    http("POST", f"/api/session/config/{sid}", {"input": {"kind": "camera", "device": dev, "codec": "", "width": 0, "height": 0, "fps": 0},
                                                 "output": {"protocol": "hls", "codec": "h264", "width": 0, "height": 0, "fps": 0, "bitrate": 0}})
    code, st = http("GET", f"/api/live/start/{sid}")
    status = lambda: http("GET", f"/api/live/status/{sid}")[1]
    check("live HLS: starts", code == 200 and wait(lambda: status().get("segments", 0) >= 2, 20, 0.2), str(st or status()))
    PLAY = """(async () => { if (!window.Hls) await new Promise((ok, no) => { const s = document.createElement('script'); s.src = '/lib/hls.min.js'; s.onload = ok; s.onerror = no; document.head.appendChild(s); });
      const v = document.createElement('video'); v.muted = true; document.body.appendChild(v); const h = new Hls({ liveDurationInfinity: true, liveSyncDurationCount: 2 });
      window.__v = v; window.__fatal = []; h.on(Hls.Events.ERROR, (e, d) => { if (d.fatal) window.__fatal.push(d.details); });
      h.loadSource('%s'); h.attachMedia(v); v.play().catch(() => {}); return 1; })()""" % f"/api/live/media/{sid}/live.m3u8"
    SHOWN = "JSON.stringify({ t: window.__v.currentTime, n: window.__v.getVideoPlaybackQuality().totalVideoFrames, fatal: window.__fatal })"
    with browser() as nav:
        nav.cdp.js(PLAY, wait_for=True)
        look = lambda: json.loads(nav.cdp.js(SHOWN))
        check("live HLS: it plays", wait(lambda: look()["n"] > 30, 15, 0.3), str(look()))
        last, n = status().get("lastSeq"), len(ups())
        t = time.time(); fault("crash")
        check("live HLS: another process, and new segments", wait(lambda: len(ups()) > n and status().get("lastSeq", 0) >= last + 2, 25, 0.2), f"{last} -> {status().get('lastSeq')} in {time.time() - t:.1f} s; {status().get('error')}")
        text = http("GET", f"/api/live/media/{sid}/live.m3u8", raw=True)[1].decode()
        check("live HLS: the playlist goes on, with a discontinuity", "#EXT-X-DISCONTINUITY\n" in text and "init-1.mp4" in text and "ENDLIST" not in text and http("GET", f"/api/live/media/{sid}/init-1.mp4", raw=True)[0] == 200, text.replace("\n", " ")[-200:])
        time.sleep(6)                             # the player gets past the cut
        a = look(); time.sleep(3); b = look()
        check("live HLS: the same player goes on past the cut", b["n"] - a["n"] > 30 and b["t"] > a["t"] + 1.5 and not b["fatal"], f"{b['n'] - a['n']} frames in 3 s; {b['fatal']}")
        http("GET", f"/api/live/stop/{sid}")
    check("live HLS: stopping frees the camera", http("POST", "/api/start/camera", {})[1].get("state") == "ready" and not status().get("live"))
else:
    time.sleep(2)
    check("1 one process: no media process is started", not any("media process" in l for l in lines()), str([l for l in lines() if "media process" in l]))
    check("2 the server works as before", http("GET", "/api/media/disk")[0] == 200)
finish()
