#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Etapa 6.9: o servidor da sessao direta dentro do appserver (Core/appserver/src/realtime_video/routes/direct_controller),
#  com um video da biblioteca. Sobe o appservertester, le a porta pela rota /api/direct e roda
#  direct_client em paralelo (1, 5, 10, 20 sessoes...). Cada cliente confere a midia real: o CRC
#  de cada quadro contra o objeto do quadro, objeto no quadro certo, mensagens em ordem. Mede o CPU
#  (tempo de processador / tempo de parede, em nucleos) e a memoria privada do appservertester em
#  cada patamar, e o que cada sessao a mais custa.
#
#  uso: python direct_load.py [--sessions 1,5,10,20] [--duration 15] [--video <id>] [--open-video <id>]
#  (Windows; o appservertester e as ferramentas compilados em Release)

import argparse, json, os, re, subprocess, sys, time, urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..'))
SERVER = os.path.join(ROOT, 'x64', 'Release', 'appservertester.exe')
CLIENT = os.path.join(ROOT, 'x64', 'Release', 'tools', 'direct_client.exe')


import ctypes
from ctypes import wintypes

_k32 = ctypes.WinDLL('kernel32', use_last_error=True)
_k32.OpenProcess.restype = wintypes.HANDLE
_k32.QueryProcessCycleTime.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_uint64)]


def _cycles(h):
    c = ctypes.c_uint64()
    _k32.QueryProcessCycleTime(h, ctypes.byref(c))
    return c.value


def _cycle_hz():
    """Ciclos por segundo de um nucleo ocupado (o TSC): um laco ocupado de 0,5 s neste processo."""
    h = _k32.GetCurrentProcess()
    c0, t0 = _cycles(h), time.perf_counter()
    while time.perf_counter() - t0 < 0.5:
        pass
    return (_cycles(h) - c0) / (time.perf_counter() - t0)


HZ = None


def process(pid):
    """(segundos de CPU, memoria privada em bytes) do processo. O CPU sai dos ciclos do processo
    (QueryProcessCycleTime) e nao do TotalProcessorTime: este e contado por tique de 15,6 ms e
    perde as threads que acordam e voltam a dormir entre dois tiques (a da sessao acorda a cada
    quadro e a cada pacote do ritmo)."""
    global HZ
    if HZ is None:
        HZ = _cycle_hz()
    h = _k32.OpenProcess(0x1000, False, pid)                  # PROCESS_QUERY_LIMITED_INFORMATION
    seg = _cycles(h) / HZ
    _k32.CloseHandle(h)
    cmd = "(Get-Process -Id %d).PrivateMemorySize64" % pid
    r = subprocess.run(['powershell', '-NoProfile', '-Command', cmd], capture_output=True, text=True)
    return seg, int(float(r.stdout.strip()))


def wait_route(http_port, seconds=20):
    end = time.time() + seconds
    while time.time() < end:
        try:
            with urllib.request.urlopen('http://127.0.0.1:%d/api/direct' % http_port, timeout=2) as r:
                j = json.loads(r.read().decode('utf-8'))
                if j.get('isActive'):
                    return j
        except OSError:
            pass
        time.sleep(0.3)
    return None


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--sessions', default='1,5,10,20')
    a.add_argument('--duration', type=float, default=15)
    a.add_argument('--http', type=int, default=1234)
    a.add_argument('--open-video', default='', help='asks for this library video through the channel (command "open <id>")')
    o = a.parse_args()
    log = open(os.path.join(os.environ.get('TEMP', '.'), 'direct_load_server.log'), 'w')
    srv = subprocess.Popen([SERVER], cwd=os.path.dirname(SERVER), stdout=log, stderr=subprocess.STDOUT)
    failures = 0
    try:
        j = wait_route(o.http)
        if not j:
            print('route /api/direct did not answer (did appservertester start? directPort in the json?)')
            return 1
        port = j['port']
        print('appservertester pid %d: direct session on port %d, video %s, tls %s' % (srv.pid, port, j['video'], j['tls']))
        time.sleep(1.0)
        cpu0, mem0 = process(srv.pid)
        t0 = time.time()
        time.sleep(3.0)
        cpu1, idle_mem = process(srv.pid)
        idle = (cpu1 - cpu0) / (time.time() - t0)
        print('idle: %.3f core, private memory %.1f MB' % (idle, idle_mem / 1e6))
        print('%8s %8s %10s %12s %12s %10s %10s %s' % ('sessions', 'cores', 'per session', 'memory MB', 'MB/session', 'frames/s', 'corromp.', 'clients'))
        for n in [int(x) for x in o.sessions.split(',') if x]:
            cmd = [CLIENT, '--server', '127.0.0.1:%d' % port, '--duration', str(o.duration), '--json', '--quiet']
            cmd += ['--fingerprint', j['fingerprint']] if j['tls'] else ['--no-tls']
            if o.open_video:
                cmd += ['--send', 'open ' + o.open_video]                  # na metade: troca o video da sessao
            cls = [subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) for _ in range(n)]
            time.sleep(min(4.0, o.duration / 3))                       # as sessoes abrem e entram no ritmo
            c0, _ = process(srv.pid)
            w0 = time.time()
            time.sleep(max(1.0, o.duration - 8))
            c1, mem = process(srv.pid)
            cores = (c1 - c0) / (time.time() - w0)
            res = []
            for c in cls:
                output, _ = c.communicate(timeout=o.duration + 60)
                m = re.search(r'^RESULT (\{.*\})$', output, re.M)
                res.append(json.loads(m.group(1)) if m else None)
            oks = sum(1 for r in res if r and r['ok'] == 1 and r['corrupted'] == 0 and r['wrong_object'] == 0 and r['matched'] > 0
                      and (not o.open_video or r.get('reply') == 'opened ' + o.open_video))
            q = sum(r['matched'] for r in res if r) / max(1.0, o.duration) / max(1, n)
            corr = sum(r['corrupted'] for r in res if r)
            failures += 0 if oks == n else 1
            print('%8d %8.3f %10.4f %12.1f %12.2f %10.1f %10d %d/%d ok' % (n, cores, (cores - idle) / n, mem / 1e6, (mem - idle_mem) / 1e6 / n, q, corr, oks, n))
            if oks < n:
                for r in res:
                    if not r or r['ok'] != 1:
                        print('   client:', r)
            time.sleep(2.0)
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()
    print('output', 1 if failures else 0)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
