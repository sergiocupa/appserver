#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Pendencia 4.10 (A8): prova por mutacao das etapas antigas que nao tinham -- 2.1 (SDP), 2.2
#  (STUN), 3.4 (integracao de longa duracao: voltas de SEQ, timestamp, ROC e TSN). As etapas com o
#  Chrome (4.1 a 4.10) ficam no fim deste arquivo (Windows).
#
#  Mesmo molde da mutation_phase6.py: cada mutacao troca um trecho exato por um defeito plausivel,
#  recompila e roda os grupos da etapa pelo CTest; tem de reprovar algum caso ("pega"). O fonte volta
#  byte a byte depois de cada uma (e se o script for interrompido). Antes, os grupos rodam sem
#  mutacao e tem de passar. Cada passo imprime a hora; build e CTest tem limite de tempo.
#
#  Linux (WSL): build proprio em $WEBRTC_BUILD/mutacao (padrao ~/.cache/webrtc-build), Release.
#  uso: python3 -u mutation_steps.py [--stage 2.1] [--jobs 4]

import argparse
import os
import subprocess
import sys
import time

WR = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
B = os.path.join(os.environ.get("WEBRTC_BUILD", os.path.expanduser("~/.cache/webrtc-build")), "mutation")
BUILD_LIMIT, CTEST_LIMIT = 900, 600

# (etapa, descricao, arquivo relativo a Core/WebRtc/, trecho original, trecho mutado, grupos do CTest)
MUTATIONS = [
    ("2.1", "a=mid ignored on read", "sdp/wrtc_sdp.c",
     'if (equal(name, "mid"))         return copy_span(m->mid, sizeof m->mid, &v);',
     'if (equal(name, "mid"))         return WRTC_OK;', "Sdp|Negociacao"),
    ("2.1", "a=rtcp-mux not marked", "sdp/wrtc_sdp.c",
     'if (equal(name, "rtcp-mux"))    { m->rtcp_mux = 1; return WRTC_OK; }',
     'if (equal(name, "rtcp-mux"))    { return WRTC_OK; }', "Sdp|Negociacao"),
    ("2.1", "setup 'active' lido como 'passive'", "sdp/wrtc_sdp.c",
     'if (equal(v, "active"))  return WRTC_SDP_ACTIVE;',
     'if (equal(v, "active"))  return WRTC_SDP_PASSIVE;', "Sdp|Negociacao"),
    ("2.1", "setup desconhecido aceito", "sdp/wrtc_sdp.c",
     "return *setup == WRTC_SDP_SETUP_NONE ? WRTC_ERROR_FORMAT : 1;", "return 1;", "Sdp|Negociacao"),
    ("2.1", "a=fingerprint not written", "sdp/wrtc_sdp.c",
     'if (m->fp[0])        ap(&o, "a=fingerprint:%s %s\\r\\n"',
     'if (0)        ap(&o, "a=fingerprint:%s %s\\r\\n"', "Sdp|Negociacao"),

    ("2.2", "STUN FINGERPRINT not checked", "stun/wrtc_stun.c",
     "if (crc != wrtc_be32(p + value)) return WRTC_ERROR_FORMAT;", "(void)crc;", "Stun|Ice"),
    ("2.2", "MESSAGE-INTEGRITY sempre aceita", "stun/wrtc_stun.c",
     "return wrtc_equal_constant_time(mac, m->bytes + pos + 4, WRTC_SHA1_SIZE) ? WRTC_OK : WRTC_ERROR_CRYPTO;",
     "return WRTC_OK;", "Stun|Ice"),
    ("2.2", "XOR-MAPPED port without the XOR", "stun/wrtc_stun.c",
     "        e->port ^= (uint16_t)(WRTC_STUN_COOKIE >> 16);", "", "Stun|Ice"),
    ("2.2", "magic cookie not checked", "stun/wrtc_stun.c",
     "if (wrtc_be32(p + 4) != WRTC_STUN_COOKIE) return 0;", "", "Stun|Ice"),

    # (a wrtc_seq16_before de base/wrtc_seq.h nao e usada pela biblioteca: a volta do SEQ e tratada na recepcao)
    ("3.4", "extended receive SEQ without the wrap", "media/wrtc_receiver.c",
     "uint64_t ext = r->has ? (uint64_t)((int64_t)r->largest + (int16_t)(uint16_t)(seq - (uint16_t)r->largest))",
     "uint64_t ext = r->has ? (uint64_t)((int64_t)r->largest + ((int64_t)seq - (int64_t)(uint16_t)r->largest))", "Integracao|Rtp|Midia"),
    ("3.4", "SCTP TSN compared without wrap", "sctp/wrtc_sctp.c",
     "static int tsn_smallest(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }",
     "static int tsn_smallest(uint32_t a, uint32_t b) { return a < b; }", "Integracao|Sctp"),
    ("3.4", "SRTP ROC does not advance on wrap", "srtp/wrtc_srtp.c",
     "    else if (sl - 32768 > sq) v = roc + 1;", "    else if (sl - 32768 > sq) v = roc;", "Integracao|Srtp"),
]


def hour():
    return time.strftime("%H:%M:%S")


def sh(cmd, log, limit):
    with open(log, "w") as f:
        try:
            return subprocess.run(cmd, stdout=f, stderr=subprocess.STDOUT, timeout=limit).returncode
        except subprocess.TimeoutExpired:
            f.write("\n*** TIME IS UP (%d s) ***\n" % limit)
            return 124


def compile_tool(jobs):
    return sh(["cmake", "--build", B, "--target", "webrtc_test", "-j", str(jobs)], B + ".build.log", BUILD_LIMIT) == 0


def test_one(groups, jobs):
    regex = r"^Core\WebRtc\.(%s)\." % groups
    rc = sh(["ctest", "--test-dir", B, "-R", regex, "-j", str(jobs), "--timeout", "180"], B + ".ctest.log", CTEST_LIMIT)
    failures = [l.strip() for l in open(B + ".ctest.log") if " - WebRtc." in l and ("(Failed" in l or "(Timeout" in l)]
    if rc == 124: failures.append(" - WebRtc.(time is up)")
    return rc, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    items_list = [m for m in MUTATIONS if not a.stage or m[0] == a.stage]
    os.makedirs(B, exist_ok=True)
    print("[%s] cmake" % hour(), flush=True)
    if sh(["cmake", "-S", WR, "-B", B, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release"], B + ".cmake.log", 300):
        print("cmake failed: %s.cmake.log" % B); return 1
    print("[%s] build without mutation" % hour(), flush=True)
    if not compile_tool(a.jobs):
        print("build without mutation failed: %s.build.log" % B); return 1
    groups = "|".join(sorted({g for m in items_list for g in m[5].split("|")}))
    print("[%s] groups without mutation: %s" % (hour(), groups), flush=True)
    rc, failures = test_one(groups, a.jobs)
    print("[%s] without mutation: %s" % (hour(), "ok" if rc == 0 else "FAILED %s" % failures), flush=True)
    if rc:
        return 1
    caught, escaped, invalid_ones = 0, [], []
    for k, (stage, desc, arq, de_, to_, gr) in enumerate(items_list, 1):
        path = os.path.join(WR, arq)
        original = open(path, "rb").read()
        text_ = original.decode("utf-8")
        crlf = "\r\n" in text_
        t = text_.replace("\r\n", "\n")
        if t.count(de_) != 1:
            invalid_ones.append("%s %s: snippet appears %d times" % (stage, desc, t.count(de_))); continue
        print("[%s] %d/%d %s %s: compilando e rodando %s" % (hour(), k, len(items_list), stage, desc, gr), flush=True)
        t0 = time.monotonic()
        try:
            new_one = t.replace(de_, to_)
            open(path, "wb").write((new_one.replace("\n", "\r\n") if crlf else new_one).encode("utf-8"))
            if not compile_tool(a.jobs):
                invalid_ones.append("%s %s: does not build (%s.build.log)" % (stage, desc, B)); continue
            rc, failures = test_one(gr, a.jobs)
        finally:
            open(path, "wb").write(original)
            assert open(path, "rb").read() == original, "source did not come back:" + path
        if rc:
            caught += 1
            print("[%s]   caught   %s %-44s %4.0f s  %s" % (hour(), stage, desc, time.monotonic() - t0,
                  ", ".join(f.split(" - ")[1].split(" ")[0] for f in failures[:3])), flush=True)
        else:
            escaped.append("%s %s" % (stage, desc))
            print("[%s]   ESCAPED  %s %-44s %4.0f s" % (hour(), stage, desc, time.monotonic() - t0), flush=True)
    print("[%s] building the right source again" % hour(), flush=True)
    compile_tool(a.jobs)
    for i in invalid_ones:
        print("  INVALIDA " + i)
    print("[%s] mutations: %d of %d caught%s" % (hour(), caught, len(items_list), (", escaparam: " + "; ".join(escaped)) if escaped else ""), flush=True)
    return 0 if caught == len(items_list) and not invalid_ones else 1


if __name__ == "__main__":
    sys.exit(main())

# 4.1 a 4.10 (Windows, com o Chrome): ver mutation_chrome.py.
