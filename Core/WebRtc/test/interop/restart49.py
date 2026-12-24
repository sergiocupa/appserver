#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 4.9: relay e reinicio com o Chrome real, nos dois papeis de oferta.
#
#  relay: o servidor TURN dos testes (test_turn_server.c, dentro da ponta C, em sockets reais)
#      e o Chrome com iceTransportPolicy "relay": o Chrome so usa o TURN. Confere: conecta, o par
#      escolhido pelo Chrome e do tipo relay, o video e o eco do canal passam, e o TURN contou o
#      trafego nos dois sentidos.
#  reinicio e troca de rede: sessao de 24 s com video em laco e eco pelo canal a cada segundo; aos
#      7 s um reinicio do ICE (pedido pelo lado que ofereceu: o Chrome com restartIce, ou a ponta
#      com wrtc_connection_restart_ice) e aos 15 s a ponta troca de rede (socket novo,
#      wrtc_connection_change_network, e nova oferta). Confere: a sessao segue (o DTLS nao e refeito, o
#      transporte do Chrome e o mesmo), o video nao para mais que 1,5 s, todos os ecos voltam, a
#      ponta conta 2 reinicios, a porta da ponta no par do Chrome muda na troca de rede.
#  relay com TURN de producao (pendencia 4.12, A11/A19): --external-turn "ip:porta usuario senha"
#      (o formato do WRTC_TURN_EXTERNAL do coturn.sh) troca o TURN da ponta por esse servidor -- o
#      coturn no WSL, por exemplo (test/tools/coturn_chrome.sh). Confere o mesmo, menos os
#      contadores do TURN da ponta (que nao sobe); confere que ele nao foi usado.
#  uso: python restart49.py [--only relay|reinicio] [--role chrome|server] [--external-turn "..."]

import argparse
import json
import sys

from signaling import EXE
from browser import find_browser, Failure
from matrix import Session, connected_ok, RES

SECONDS = 24


def largest_gap(frames, from_ms=1000):
    t = [x[1] for x in frames if x[1] >= from_ms]
    return max([b - a for a, b in zip(t, t[1:])] or [0])


def ip_towards(address):
    """O IP local da interface que leva a 'ip:porta' (com o coturn no WSL: o do Windows na rede do WSL)."""
    import socket
    ip, port = address.rsplit(":", 1)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((ip, int(port)))
        return s.getsockname()[0]
    finally:
        s.close()


def session(role, browser, relay, externo=None):
    import os
    # TURN fora desta maquina: a ponta anuncia o IP que o TURN alcanca, nao 127.0.0.1 (signaling.c)
    if relay and externo:
        os.environ["WRTC_SIGNALING_HOST"] = ip_towards(externo.split()[0])
    else:
        os.environ.pop("WRTC_SIGNALING_HOST", None)
    prepare = [("L", "")] if relay and not externo else []
    prepare.append(("V", ""))
    s = Session(f"{'relay' if relay else 'restarting'}49", role, browser, [], prepare)
    r = None
    try:
        if relay:
            if externo:
                address, user, password = externo.split()
                server = {"urls": f"turn:{address}?transport=udp", "username": user, "credential": password}
            else:
                port = next(e["text"] for e in s.bridge.events_list if e["type"] == "L")
                server = {"urls": f"turn:127.0.0.1:{port}?transport=udp", "username": "chrome", "credential": "password49"}
            s.js("window.config49 = " + json.dumps({"iceServers": [server],
                                                    "iceTransportPolicy": "relay"}) + "; window.partialCollect49 = true;")
        steps_list = [] if relay else [{"em": 7, "action": "restarting"}, {"em": 15, "action": "swap"}]
        s.js(f"window.startSession49({json.dumps(role)}, {SECONDS}, {json.dumps(steps_list)})", wait_for=False)
        r = s.result_("result49", SECONDS + 40)
    finally:
        console = s.close_fn()
    stats = [json.loads(e["text"]) for e in s.bridge.events_list if e["type"] == "T"]
    (RES / f"{'relay' if relay else 'restarting'}49-{role}.json").write_text(
        json.dumps({"page": r, "server": stats, "console": console,
                    "signaling": [e for e in s.bridge.events_list if e["type"] not in "TK"]}, ensure_ascii=False, indent=1), encoding="utf-8")
    if r is None:
        return ["the test did not finish"], {}
    if r.get("error"):
        return [r["error"]], {}
    if not connected_ok(r):
        return ["ICE/DTLS did not connect"], {}
    errors_list, res = [], {}
    frames, line, ecos = r.get("frames", []), r.get("line", []), r.get("echoes", [])
    res["frames"] = len(frames)
    res["max_gap_ms"] = largest_gap(frames)
    res["echoes"] = f"{len(ecos)}/{r.get('sentItems')}"
    res["states"] = sorted({x.get("state") for x in line})
    res["events"] = r.get("events")
    if len(frames) < (SECONDS - 3) * 13:
        errors_list.append(f"so {len(frames)} frames in{SECONDS} s")
    if res["max_gap_ms"] > 1500:
        errors_list.append(f"the video stopped{res['max_gap_ms']} ms")
    if len(ecos) < (r.get("sentItems") or 0) - 1:
        errors_list.append(f"channel echoes:{res['echoes']}")
    if any(x.get("state") != "connected" for x in line):
        errors_list.append(f"the Chrome connection left connected:{res['states']}")
    ult = stats[min(len(stats), SECONDS) - 1] if stats else {}
    if any(e[0].startswith("error") for e in r.get("events") or []):
        errors_list.append(f"errors in signaling:{[e for e in r['events'] if e[0].startswith('error')]}")
    if relay:
        kinds = {(x.get("local_type"), x.get("remote_type")) for x in line if x.get("local_type")}
        res["par_chrome"] = sorted(map(str, kinds))
        res["turn"] = {"allocations": ult.get("turn_alloc"), "to_peer": ult.get("turn_peer"), "to_client": ult.get("turn_client")}
        if not kinds or any(lt != "relay" for lt, _ in kinds):
            errors_list.append(f"Chrome did not stay on relay only:{kinds}")
        if externo:
            res["turn_external"] = externo.split()[0]
            if ult.get("turn_alloc"):
                errors_list.append(f"with external TURN, the side's TURN should have no allocation:{res['turn']}")
        elif not ult.get("turn_peer") or not ult.get("turn_client") or ult.get("turn_peer") < 300 or ult.get("turn_client") < 300:
            errors_list.append(f"TURN did not carry the traffic:{res['turn']}")
    else:
        transports = {x.get("transport") for x in line if x.get("transport")}
        dtls = {x.get("dtls") for x in line if x.get("dtls")}
        ports = [x.get("remote_port") for x in line if x.get("remote_port")]
        ufrags = []
        for x in line:
            if x.get("ufrag") and (not ufrags or ufrags[-1] != x["ufrag"]):
                ufrags.append(x["ufrag"])
        res.update({"transports": len(transports), "dtls": sorted(dtls), "peer_ports": sorted(set(ports)),
                    "chrome_ufrags": len(ufrags), "peer_restarts": ult.get("restarts"),
                    "dtls_peer": sorted({x.get("dtls") for x in stats[:SECONDS]})})
        if len(transports) != 1 or dtls != {"connected"}:
            errors_list.append(f"Chrome DTLS/transport changed:{transports} {dtls}")
        if ult.get("restarts") != 2:
            errors_list.append(f"the side counted{ult.get('restarts')} ICE restarts (2 expected)")
        if len(set(ports)) < 2:
            errors_list.append(f"the side's port in the Chrome pair did not change on the network switch:{sorted(set(ports))}")
        if len(ufrags) < 2:
            errors_list.append("the Chrome ufrag did not change (ICE restart did not happen)")
    errors_list += [e["text"] for e in s.bridge.events_list if e["type"] == "X"]
    errors_list += console
    return errors_list, res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--browser")
    ap.add_argument("--only", choices=("relay", "restarting"))
    ap.add_argument("--role", choices=("chrome", "server"))
    ap.add_argument("--external-turn", help='"ip:porta usuario senha" (so o relay usa)')
    args = ap.parse_args()
    browser = find_browser(args.browser)
    if not browser:
        return 77
    if not EXE.is_file():
        return 1
    RES.mkdir(parents=True, exist_ok=True)
    failures = []
    for name in ([args.only] if args.only else ["relay", "restarting"]):
        for role in ([args.role] if args.role else ["chrome", "server"]):
            try:
                errors_list, res = session(role, browser, name == "relay", args.external_turn)
            except (Failure, OSError, RuntimeError, TimeoutError, ValueError, StopIteration) as e:
                errors_list, res = [f"{type(e).__name__}: {e}"], {}
            print(f"{name:8} {role:6} {'OK' if not errors_list else 'FAILED'} {json.dumps(res, ensure_ascii=False)}", flush=True)
            failures += [f"{name} {role}: {e}" for e in errors_list]
    for e in failures:
        print("FAIL", e)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
