#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Pendencia 8.1: o zero da medida de sincronia A/V. Roda na pagina de interop a calibracao
#  (runCalibraAV81: um par audio/video gerado na pagina, de uma conexao do Chrome para outra, medido
#  pelo mesmo caminho da 4.5) e mostra a defasagem medida em cada quadro claro, ja sem o desvio da
#  fonte. Esse e o zero: o que o medidor e a recepcao do Chrome poem sem o nosso servidor no meio.
#  Uso: python calibrate81.py [--fps 15] [--rounds 3]   (77 sem navegador)
#  A funcao e matriz.zero_da_medida, que o av.py e a matriz usam a cada rodada.

import argparse, functools, http.server, json, statistics, sys, threading, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))
sys.path.insert(0, str(HERE))
from browser import Browser, find_browser, Failure   # noqa: E402
from matrix import shown_deviations, measure_zero         # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--fps", type=int, default=15)
    ap.add_argument("--rounds", type=int, default=3)
    a = ap.parse_args()
    exe = find_browser(a.browser)
    if not exe:
        print("browser not found"); return 77
    h = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(HERE)))
    threading.Thread(target=h.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{h.server_address[1]}/index.html"
    zeros = []
    try:
        with Browser(exe, extras=["--autoplay-policy=no-user-gesture-required"], url=url) as nav:
            for i in range(a.rounds):
                z, d, r = measure_zero(nav.cdp.js, a.fps)
                print(f"[{time.strftime('%H:%M:%S')}] calibracao {i + 1} ({a.fps} qps): offsets {d}, zero {z}, source{r and r.get('source')}, latency {r and r.get('latency')}", flush=True)
                if d is None and r:
                    print("   without measurement:", r.get("error"), "beeps", len(r.get("beeps") or []), "brights", len(r.get("flashes") or []),
                          "trackTime", len(r.get("trackTime") or []), "displayed", len(r.get("displayed") or []), "offsets", shown_deviations(r) if not r.get("error") else None, flush=True)
                if z is not None:
                    zeros.append(z)
    except (Failure, OSError) as e:
        print("excecao:", e); return 1
    finally:
        h.shutdown()
    print("zeros", zeros)
    return 0 if zeros else 1


if __name__ == "__main__":
    sys.exit(main())
