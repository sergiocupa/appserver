#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 6.11: prova por mutacao das etapas 6.2 a 6.8 (a 6.9 e no Windows, com o appservertester:
#  ver o fim deste arquivo). Cada mutacao troca um trecho exato de um fonte por um defeito
#  plausivel, recompila o webrtc_test e roda os grupos da etapa pelo CTest: a mutacao tem de
#  reprovar algum caso ("pega"). O fonte volta byte a byte depois de cada uma, e tambem se o
#  script for interrompido. Antes das mutacoes, os mesmos grupos rodam sem mutacao e tem de passar.
#
#  Linux (WSL): build proprio em $WEBRTC_BUILD/mutacao (padrao ~/.cache/webrtc-build), Release.
#  uso: python3 mutation_phase6.py [--stage 6.3] [--jobs 4]

import argparse
import os
import subprocess
import sys
import time

WR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
B = os.path.join(os.environ.get("WEBRTC_BUILD", os.path.expanduser("~/.cache/webrtc-build")), "mutation")

# (etapa, descricao, arquivo relativo a Core/WebRtc/, trecho original, trecho mutado, grupos do CTest)
MUTATIONS = [
    ("6.2", "end of the TCP connection seen as 'nothing now'", "base/wrtc_tcp.c",
     "if (r == 0) return WRTC_ERROR_CLOSED;", "if (r == 0) return 0;", "Base|Motor|Direto"),
    ("6.2", "TCP send with a full buffer becomes an error", "base/wrtc_tcp.c",
     "if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;\n        return (errno == EPIPE",
     "if (errno == EAGAIN || errno == EWOULDBLOCK) return WRTC_ERROR;\n        return (errno == EPIPE", "Base|Motor|Direto"),
    ("6.2", "refused TCP connection seen as connected", "base/wrtc_tcp.c",
     "|| so != 0 ||", "||", "Base|Motor|Direto"),
    ("6.2", "engine delivers an event to an already closed session", "engine/wrtc_engine.c",
     "if (e.p->ops->alive(e.p)) e.p->ops->deliver(e.p, e.ev);", "e.p->ops->deliver(e.p, e.ev);", "Motor|Executor|Direto"),

    ("6.3", "authenticated mode replaced by GCM", "srtp/wrtc_protection.c",
     "int profile = c->mode == WRTC_PROTECTION_CIPHERED ? WRTC_SRTP_PROFILE_AEAD_GCM : WRTC_SRTP_PROFILE_NULL_80;",
     "int profile = WRTC_SRTP_PROFILE_AEAD_GCM;", "Protecao|Direto"),
    ("6.3", "RTP of the verified mode accepted without checking the CRC", "srtp/wrtc_protection.c",
     "r = wrtc_rtp_crc_check(packet, n, p->ext_crc); if (r == WRTC_OK) r = (int)n;", "r = (int)n;", "Protecao|Direto"),
    ("6.3", "RTCP of the verified mode accepted without checking the CRC", "srtp/wrtc_protection.c",
     "r = wrtc_rtcp_crc_check(packet, n); break;", "r = (int)n; break;", "Protecao|Direto"),
    ("6.3", "pacote recusado pela cripto contado como malformado", "srtp/wrtc_protection.c",
     "if (r == WRTC_ERROR_CRYPTO) p->ct.refused_count++;", "if (0) p->ct.refused_count++;", "Protecao|Direto"),

    ("6.4", "S bit (first piece) never set", "media/formats/wrtc_fmt_object.c",
     "c[0] = e->pos == 0 ? S_BIT : 0;", "c[0] = 0;", "Objeto|Direto"),
    ("6.4", "reserved bits of the descriptor not checked", "media/formats/wrtc_fmt_object.c",
     "if (n < 1 || (c[0] & 0x7F)) return WRTC_ERROR_FORMAT;", "if (n < 1) return WRTC_ERROR_FORMAT;", "Objeto|Direto"),
    ("6.4", "ts_ref read one byte earlier", "media/formats/wrtc_fmt_object.c",
     "if (ts_ref) *ts_ref = wrtc_be32(q + 4);", "if (ts_ref) *ts_ref = wrtc_be32(q + 3);", "Objeto|Direto"),
    ("6.4", "marker (last piece) on every piece", "media/formats/wrtc_fmt_object.c",
     "*last = e->pos >= e->n;", "*last = 1;", "Objeto|Direto"),

    ("6.5", "FEC column never added", "media/fec/wrtc_fec.c",
     "if (g->D >= 2) sum(&g->col[i % g->L], p, n);", "if (0) sum(&g->col[i % g->L], p, n);", "Fec|Direto"),
    ("6.5", "payload XOR shifted one byte in the repair", "media/fec/wrtc_fec.c",
     "for (size_t k = 12; k < x->n; k++) c[8 + k - 12] ^= x->d[k];", "for (size_t k = 13; k < x->n; k++) c[8 + k - 12] ^= x->d[k];", "Fec|Direto"),
    ("6.5", "repair with 2 packets missing", "media/fec/wrtc_fec.c",
     "if (n_missing > 1) return 0;", "if (n_missing > 2) return 0;", "Fec|Direto"),
    ("6.5", "repair size without check", "media/fec/wrtc_fec.c",
     "if (tam > rp->n || tam + 12 > WRTC_FEC_PACKET_MAX) { r->ct.malformed++; return -1; }",
     "if (0) { r->ct.malformed++; return -1; }", "Fec|Direto"),

    ("6.6", "key frame requests without limit", "direct/wrtc_direct.c",
     "if (x->keys_requested && now - x->last_key_us < interval) return;", "", "Direto"),
    ("6.6", "session never goes to no traffic", "direct/wrtc_direct.c",
     "if (d->state == WRTC_DIRECT_ACTIVE && muted) change_state(d, WRTC_DIRECT_NO_TRAFFIC);",
     "if (0) change_state(d, WRTC_DIRECT_NO_TRAFFIC);", "Direto"),
    ("6.6", "session does not go back to active when traffic returns", "direct/wrtc_direct.c",
     "else if (d->state == WRTC_DIRECT_NO_TRAFFIC && !muted) change_state(d, WRTC_DIRECT_ACTIVE);",
     "else if (0) change_state(d, WRTC_DIRECT_ACTIVE);", "Direto"),
    ("6.6", "message with the reserved byte set accepted", "direct/wrtc_direct_msg.c",
     "if (buf[0] < WRTC_DMSG_HELLO || buf[0] > WRTC_DMSG_CONFIRM || buf[1] != 0) return WRTC_ERROR_FORMAT;",
     "if (buf[0] < WRTC_DMSG_HELLO || buf[0] > WRTC_DMSG_CONFIRM) return WRTC_ERROR_FORMAT;", "Direto"),

    ("6.7", "object matched with any frame", "test/direct_sample.c",
     "if (c->ts[num % DA_JANELA] == ts_ref) c->c.casados++;", "if (c->ts[num % DA_JANELA] == ts_ref || 1) c->c.casados++;", "Direto"),
    ("6.7", "frame CRC not checked against the object", "test/direct_sample.c",
     "if (crc_quadro == crc_objeto) c->c.casados++;", "if (crc_quadro == crc_objeto || 1) c->c.casados++;", "Direto"),
    ("6.7", "media/ including sdp/ (layer rule)", "media/formats/wrtc_fmt_object.c",
     '#include "base/wrtc_bytes.h"', '#include "base/wrtc_bytes.h"\n#include "sdp/wrtc_sdp.h"', "Arquitetura"),

    ("6.8", "automatic FEC does not turn off at the bottleneck", "direct/wrtc_direct.c",
     "if (d->overload_us && now - d->overload_us < 10000000u) target = 0;", "if (0) target = 0;", "Direto|Fluxo|Integracao"),
    ("6.8", "row and column FEC never turns on with high loss", "direct/wrtc_direct.c",
     "if (x->loss >= 0.05 || x->last_value >= 0.10) target = 2;", "if (0) target = 2;", "Direto|Fluxo|Integracao"),
    ("6.8", "radio proxy without the bandwidth limit", "test/test_proxy_udp.c",
     "if (!e.bloqueado && !burst && !perdeu && e.rate_bps)", "if (0)", "Direto|Fluxo|Integracao"),
]


def sh(cmd, log):
    with open(log, "w") as f:
        return subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT).returncode


def compile_tool(jobs):
    return sh(["cmake", "--build", B, "--target", "webrtc_test", "-j", str(jobs)], B + ".build.log") == 0


def test_one(groups, jobs):
    regex = r"^Core\WebRtc\.(%s)\." % groups
    rc = sh(["ctest", "--test-dir", B, "-R", regex, "-j", str(jobs), "--timeout", "300"], B + ".ctest.log")
    failures = [l.strip() for l in open(B + ".ctest.log") if " - WebRtc." in l and ("(Failed" in l or "(Timeout" in l)]
    return rc, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    items_list = [m for m in MUTATIONS if not a.stage or m[0] == a.stage]
    os.makedirs(B, exist_ok=True)
    if sh(["cmake", "-S", WR, "-B", B, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release"], B + ".cmake.log"):
        print("cmake failed: %s.cmake.log" % B); return 1
    # sem mutacao, os grupos tem de passar (senao "pega" nao quer dizer nada)
    if not compile_tool(a.jobs):
        print("build without mutation failed: %s.build.log" % B); return 1
    groups = "|".join(sorted({g for m in items_list for g in m[5].split("|")}))
    rc, failures = test_one(groups, a.jobs)
    print("without mutation (%s): %s" % (groups, "ok" if rc == 0 else "FAILED %s" % failures), flush=True)
    if rc:
        return 1
    caught, escaped, invalid_ones = 0, [], []
    for stage, desc, arq, de_, to_, gr in items_list:
        path = os.path.join(WR, arq)
        original = open(path, "rb").read()
        text_ = original.decode("utf-8")
        if text_.count(de_) != 1:
            invalid_ones.append("%s %s: snippet appears %d times" % (stage, desc, text_.count(de_))); continue
        t0 = time.monotonic()                                # o relogio de parede do WSL salta
        try:
            open(path, "wb").write(text_.replace(de_, to_).encode("utf-8"))
            if not compile_tool(a.jobs):
                invalid_ones.append("%s %s: does not build (%s.build.log)" % (stage, desc, B)); continue
            rc, failures = test_one(gr, a.jobs)
        finally:
            open(path, "wb").write(original)
            assert open(path, "rb").read() == original, "source did not come back:" + path
        if rc:
            caught += 1
            print("  caught   %s %-52s %4.0f s  %s" % (stage, desc, time.monotonic() - t0, ", ".join(f.split(" - ")[1].split(" ")[0] for f in failures[:3])), flush=True)
        else:
            escaped.append("%s %s" % (stage, desc))
            print("  ESCAPED  %s %-52s %4.0f s" % (stage, desc, time.monotonic() - t0), flush=True)
    compile_tool(a.jobs)                                           # build de volta ao fonte certo
    for i in invalid_ones:
        print("  INVALIDA " + i)
    print("mutations: %d of %d caught%s" % (caught, len(items_list), (", escaparam: " + "; ".join(escaped)) if escaped else ""))
    return 0 if caught == len(items_list) else 1


if __name__ == "__main__":
    sys.exit(main())

# 6.9 (Windows): o servidor no appservertester. Mutacao no Core/appserver/src/realtime_video/routes/direct_controller.c:
# o CRC do objeto sai trocado (crc_nals(...) ^ 1u); com o appservertester recompilado,
# 'python direct_load.py --sessions 1 --duration 10' tem de sair com 1 (cliente nao confere).
