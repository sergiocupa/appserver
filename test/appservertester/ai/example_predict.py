"""Minimal AI on the appserver (docs/plano-primeiro-uso-appserver.html, 11.4).

Reads the newest camera frame (I420) from the local route, "predicts" (here: the brightest 64x64
block, as a stand-in for a real model) and sends the result tied to the frame. Whoever watches the
camera by RTC direct gets it in the "ai" field of the frame object.

    python example_predict.py --api http://127.0.0.1:8080 --seconds 30

A stream of the camera must be open (POST /api/stream {"url":"camera:"} by a viewer); the first read
asks the server for frames, so the first answers may be 204.
"""
import argparse, json, struct, time, urllib.request

def frame(api, source):
    with urllib.request.urlopen(f"{api}/api/ai/frame/{source}", timeout=5) as r:
        if r.status == 204:
            return None
        b = r.read()
    if len(b) < 32 or b[:4] != b"AIF1":
        return None
    number, capture, w, h = struct.unpack_from("<Qqii", b, 4)
    return number, capture, w, h, b[32:32 + w * h]          # the Y plane is enough here

def predict(y, w, h, block=64):
    best, bx, by = -1, 0, 0
    for yy in range(0, h - block + 1, block):
        for xx in range(0, w - block + 1, block):
            s = sum(y[(yy + k) * w + xx] for k in range(0, block, 16))   # 4 samples per block
            if s > best:
                best, bx, by = s, xx, yy
    return {"boxes": [{"x": bx / w, "y": by / h, "w": block / w, "h": block / h, "label": "bright", "score": round(best / (4 * 255), 3)}]}

def main():
    a = argparse.ArgumentParser()
    a.add_argument("--api", default="http://127.0.0.1:8080")
    a.add_argument("--source", default="camera")
    a.add_argument("--seconds", type=float, default=30)
    a.add_argument("--delay", type=float, default=0, help="seconds per prediction: a slow AI on purpose (T11.2)")
    o = a.parse_args()
    end, n, last = time.time() + o.seconds, 0, None
    while time.time() < end:
        f = frame(o.api, o.source)
        if not f or f[0] == last:
            time.sleep(0.05)
            continue
        number, capture, w, h, y = f
        last = number
        if o.delay: time.sleep(o.delay)
        body = json.dumps({"source": o.source + ":", "frame": number, "capture": capture, "result": predict(y, w, h)}).encode()
        urllib.request.urlopen(urllib.request.Request(f"{o.api}/api/ai/result", body, {"Content-Type": "application/json"}), timeout=5).read()
        n += 1
        print(f"frame {number} {w}x{h}: result sent ({n})", flush=True)
    print(f"done: {n} result(s)")

if __name__ == "__main__":
    main()
