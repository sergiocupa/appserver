#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Servidor HTTP de teste 4.1: entrega index.html ao Chrome e troca SDP e
#  candidatos com a ponta C pelo socket UDP local. Nao usa servico externo.

import argparse
import http.server
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(HERE.parent / "tools"))
from browser import Browser, find_browser, Failure  # noqa: E402

EXE = ROOT / "x64" / "Release" / "tools" / "signaling.exe"
PAGE = (HERE / "index.html").read_bytes()


class Bridge:
    def __init__(self, output, extras=()):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        tmp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        tmp.bind(("127.0.0.1", 0))
        self.port_c = tmp.getsockname()[1]
        tmp.close()
        self.destination = ("127.0.0.1", self.port_c)
        self.events_list = []
        self.lock = threading.Condition()
        self.alive = True
        self.log = open(output, "w", encoding="utf-8")
        self.listen = threading.Thread(target=self._listen, daemon=True)
        self.listen.start()
        self.proc = subprocess.Popen(
            [str(EXE), str(self.port_c), str(self.port), *extras],
            stdout=self.log, stderr=subprocess.STDOUT, cwd=str(ROOT))

    def _listen(self):
        while self.alive:
            try:
                data, origin = self.sock.recvfrom(65535)
            except socket.timeout:
                continue
            except OSError:
                break
            if origin != self.destination or not data:
                continue
            with self.lock:
                self.events_list.append({"id": len(self.events_list) + 1,
                                     "type": chr(data[0]),
                                     "text": data[1:].decode("utf-8", "replace")})
                self.lock.notify_all()

    def send_cmd(self, kind, text_=""):
        data = kind.encode("ascii") + text_.encode("utf-8")
        if len(data) > 65000:
            raise ValueError("signaling message too big")
        self.sock.sendto(data, self.destination)

    def since(self, cursor):
        with self.lock:
            if len(self.events_list) <= cursor:
                self.lock.wait(0.2)
            return self.events_list[cursor:]

    def wait_for(self, kind, seconds=10):
        end = time.monotonic() + seconds
        with self.lock:
            while time.monotonic() < end:
                for ev in self.events_list:
                    if ev["type"] == kind:
                        return ev
                    if ev["type"] == "X":
                        raise RuntimeError(ev["text"])
                self.lock.wait(0.1)
        raise TimeoutError(f"C side did not send{kind}")

    def close_fn(self):
        try:
            self.send_cmd("Q")
            self.proc.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.alive = False
        self.sock.close()
        self.listen.join(timeout=1)
        self.log.close()


def server(bridge, counts):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            u = urlsplit(self.path)
            if u.path == "/":
                body, kind = PAGE, "text/html; charset=utf-8"
            elif u.path == "/events":
                after = int(parse_qs(u.query).get("after", ["0"])[0])
                body = json.dumps({"events": bridge.since(after)}).encode()
                kind = "application/json"
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            mapping = {"/start": "O", "/offer": "A", "/answer": "R",
                    "/candidate": "C", "/end": "F", "/go": "G",
                    "/restart": "Z", "/swap": "W"}
            if self.path not in mapping:
                self.send_error(404)
                return
            n = int(self.headers.get("Content-Length", "0"))
            if n > 65000:
                self.send_error(413)
                return
            text = self.rfile.read(n).decode("utf-8")
            bridge.send_cmd(mapping[self.path], text)
            counts[self.path] = counts.get(self.path, 0) + 1
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

    s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    s.daemon_threads = True
    t = threading.Thread(target=s.serve_forever, daemon=True)
    t.start()
    return s, t


def run_(role, browser, output):
    bridge = Bridge(output / f"ponta-{role}.log")
    http = None
    try:
        bridge.wait_for("P")
        counts = {}
        http, thread = server(bridge, counts)
        url = f"http://127.0.0.1:{http.server_address[1]}/"
        with Browser(browser, extras=["--allow-loopback-in-peer-connection"], url=url) as nav:
            if not nav.cdp:
                return None, "no browser found"
            print("browser:", nav.version())
            result_ = nav.cdp.js(f"window.runSignaling({json.dumps(role)})")
            console_errors = nav.cdp.errors_list()
        events_list = bridge.events_list[:]
        (output / f"events-{role}.json").write_text(
            json.dumps({"page": result_, "http": counts, "server": events_list,
                        "console": console_errors}, indent=2, ensure_ascii=False),
            encoding="utf-8")
        c_candidates = sum(ev["type"] == "C" for ev in events_list)
        expected_value = "A" if role == "chrome" else "O"
        errors_list = []
        if result_.get("error"):
            errors_list.append(result_["error"])
        if result_.get("browserState") != "connected" or not result_.get("serverConnected"):
            errors_list.append("the two sides did not connect")
        if result_.get("localCandidates", 0) < 1 or result_.get("remoteCandidates", 0) < 1 or c_candidates < 1:
            errors_list.append("explicit exchange of candidates missing")
        if result_.get("offerBytes", 0) < 100 or result_.get("answerBytes", 0) < 100:
            errors_list.append("SDP offer/answer missing")
        if not any(ev["type"] == expected_value for ev in events_list):
            errors_list.append("C side did not produce offer/answer")
        if role == "chrome" and (counts.get("/offer") != 1 or counts.get("/candidate", 0) < 1):
            errors_list.append("page did not publish offer/candidates")
        if role == "server" and (counts.get("/start") != 1 or counts.get("/answer") != 1 or counts.get("/candidate", 0) < 1):
            errors_list.append("page did not publish answer/candidates")
        if any(ev["type"] == "X" for ev in events_list):
            errors_list.extend(ev["text"] for ev in events_list if ev["type"] == "X")
        if console_errors:
            errors_list.extend(console_errors)
        print(role, json.dumps(result_, ensure_ascii=False), "HTTP", counts, "C candidates", c_candidates)
        return result_, "; ".join(errors_list)
    finally:
        if http:
            http.shutdown()
            http.server_close()
            thread.join(timeout=2)
        bridge.close_fn()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--output", default=str(Path(tempfile.gettempdir()) / "webrtc-41"))
    args = ap.parse_args()
    if not EXE.is_file():
        print("signaling.exe missing; build the tools")
        return 1
    if not find_browser(args.browser):
        print("browser not found")
        return 77
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    failures = []
    for role in ("chrome", "server"):
        try:
            _, error = run_(role, args.browser, output)
            if error:
                failures.append(f"{role}: {error}")
        except (Failure, OSError, RuntimeError, TimeoutError, ValueError) as e:
            failures.append(f"{role}: {e}")
    for error in failures:
        print("FAIL", error)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
