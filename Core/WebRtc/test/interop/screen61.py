#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Pendencia 6.1: o rotulo de codec do player no HLS. O player mostrava "H264/AAC" fixo em todo HLS,
#  mesmo num HLS em H.265; agora mostra o que o CODECS da variante diz (o hls.js os le do master).
#  Gera tres HLS fMP4 com o FFmpeg -- H.264, H.265 (hvc1) e AV1 -- com audio AAC, numa pasta web
#  propria (APPSERVERTESTER_WEB: copia da pagina do appservertester; a biblioteca do usuario nao e
#  tocada), abre cada um no player (open_hls) e confere o painel: video H264 / H265 / AV1, audio AAC.
#  O H.265 so e conferido se o Chrome daqui toca HEVC por MSE (sem GPU com HEVC, ele recusa a
#  variante): sem isso, o caso o pula e diz. Confere tambem que o segmento que o player usa para as
#  marcas da barra e o do manifesto.
#  uso: python screen61.py   (77 sem navegador)

import json, os, shutil, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
from browser import Browser, find_browser, Failure   # noqa: E402
import ffmpeg_media                                          # noqa: E402
import realtime83                                              # noqa: E402

SERVER, PORT, RES = realtime83.SERVER, realtime83.PORT, realtime83.RES
ROOT = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
WEB_ORIGIN = os.path.join(ROOT, "test", "appservertester", "web")
WEB = os.path.join(RES, "screen61-web")
CASES = [("h264", ["-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p"], "H264"),
         ("h265", ["-c:v", "libx265", "-preset", "veryfast", "-pix_fmt", "yuv420p", "-tag:v", "hvc1"], "H265"),
         ("av1",  ["-c:v", "libsvtav1", "-preset", "10", "-pix_fmt", "yuv420p"], "AV1")]


def prepare_web():
    shutil.rmtree(WEB, ignore_errors=True)
    os.makedirs(WEB)
    for name in os.listdir(WEB_ORIGIN):
        if name == "hls" or name.endswith(".bin"):
            continue
        o = os.path.join(WEB_ORIGIN, name)
        (shutil.copytree if os.path.isdir(o) else shutil.copy2)(o, os.path.join(WEB, name))
    os.makedirs(os.path.join(WEB, "hls"))


def generate_hls(name, args_video):
    ff, _ = ffmpeg_media.find()
    folder = os.path.join(WEB, "hls", "t61-" + name)
    os.makedirs(folder)
    cmd = [ff, "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30", "-f", "lavfi", "-i", "sine=f=440:sample_rate=48000",
           "-t", "6", "-map", "0:v", "-map", "1:a"] + args_video + ["-g", "60", "-c:a", "aac", "-b:a", "96k",
           "-f", "hls", "-hls_time", "2", "-hls_segment_type", "fmp4", "-hls_playlist_type", "vod", "-master_pl_name", "master.m3u8",
           "video.m3u8"]
    # dentro da pasta do HLS: o FFmpeg grava o init.mp4 na pasta corrente, nao ao lado da playlist
    r = subprocess.run(cmd, capture_output=True, text=True, cwd=folder)
    if r.returncode != 0:
        return None, r.stderr.strip()[-200:]
    master = open(os.path.join(folder, "master.m3u8"), encoding="utf-8").read()
    return master, None


JS = r"""
(async (url, mime) => {
  const end = performance.now() + 15000;
  let vp = null;
  while (performance.now() < end) { vp = document.querySelector('video-player'); if (vp && vp.shadowRoot && vp.open_hls && vp.shadowRoot.getElementById('stat-vcodec') && vp.video) break; await new Promise(z => setTimeout(z, 100)); }
  if (!vp) return {error: 'without o player'};
  const supports = window.MediaSource ? MediaSource.isTypeSupported(mime) : false;
  const sr = vp.shadowRoot;
  sr.getElementById('stat-vcodec').textContent = '?'; sr.getElementById('stat-acodec').textContent = '?';
  vp._codecs_playing = null;
  vp.manifest = {duration: 6, segmentDuration: 2, tracks: []};
  vp.open_hls(url, 0);
  const errs = []; try { vp.hls.on(window.Hls.Events.ERROR, (e, d) => errs.push(d.type + ':' + d.details + (d.fatal ? ':fatal' : ''))); } catch (e) { errs.push('without hls ' + e); }
  const until = performance.now() + 15000;
  while (performance.now() < until && !vp._codecs_playing) await new Promise(z => setTimeout(z, 100));
  await new Promise(z => setTimeout(z, 500));
  return {supports, playing: vp._codecs_playing, vcodec: sr.getElementById('stat-vcodec').textContent, acodec: sr.getElementById('stat-acodec').textContent,
          time: vp.video.currentTime, paused: vp.video.paused, ready: vp.video.readyState, videoError: vp.video.error && vp.video.error.message, hlsErrors: errs.slice(0, 5), muted: vp.video.muted, segments: vp.segment_count ? vp.segment_count(null) : null,
          level: vp.hls && vp.hls.levels && vp.hls.levels[0] ? {v: vp.hls.levels[0].videoCodec, a: vp.hls.levels[0].audioCodec} : null};
})(%URL%, %MIME%)
"""


def main():
    nav = find_browser(None)
    if not nav:
        print("browser not found"); return 77
    if not os.path.exists(SERVER):
        print("without", SERVER); return 1
    if not realtime83.free_port(PORT):
        print("port %d is busy (another appservertester?)" % PORT); return 1
    os.makedirs(RES, exist_ok=True)
    prepare_web()
    generated, errors_list = {}, []
    for name, args, label in CASES:
        master, err = generate_hls(name, args)
        if not master:
            print("without %s in the local FFmpeg (%s): left out" % (name, err)); continue
        cod = next((l.split('CODECS="')[1].split('"')[0] for l in master.splitlines() if "CODECS=" in l), "")
        generated[name] = (label, cod)
        print("%s: CODECS=%s" % (name, cod), flush=True)
    env = dict(os.environ, APPSERVERTESTER_WEB=WEB)
    log = open(os.path.join(RES, "screen61-server.log"), "w")
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT, env=env)
    try:
        if not realtime83.wait_server():
            print("appservertester did not answer"); return 1
        with Browser(nav, extras=["--autoplay-policy=no-user-gesture-required"], url="http://127.0.0.1:%d/" % PORT) as n:
            for name, (label, cod) in generated.items():
                mime = 'video/mp4; codecs="%s"' % cod.split(",")[0]
                r = n.cdp.js(JS.replace("%URL%", json.dumps("/hls/t61-%s/master.m3u8" % name)).replace("%MIME%", json.dumps(mime)))
                print("%-5s %s" % (name, r), flush=True)
                if not r or r.get("error"):
                    errors_list.append("%s: %s" % (name, r)); continue
                if not r["supports"]:
                    print("%s: the local Chrome does not play %s through MSE: the label is not checked" % (name, cod.split(",")[0]), flush=True)
                    continue
                if r["vcodec"] != label or r["acodec"] != "AAC":
                    errors_list.append("%s: the panel shows %s/%s (expected %s/AAC; CODECS %s)" % (name, r["vcodec"], r["acodec"], label, cod))
                if r["segments"] != 3:
                    errors_list.append("%s: %s segment marks (6 s / 2 s manifest segment = 3)" % (name, r["segments"]))
            if sum(1 for name in generated if name != "h264") == 0:
                errors_list.append("no HLS other than H.264 to prove the label is not fixed")
            errors_list += ["console: %s" % c for c in n.cdp.errors_list()[:3] if "favicon" not in c and "session" not in c]
    except (Failure, OSError) as e:
        errors_list.append("excecao: %s" % e)
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
        log.close()
    for e in errors_list:
        print("FAIL", e)
    print("OK" if not errors_list else "FAILED")
    return 1 if errors_list else 0


if __name__ == "__main__":
    sys.exit(main())
