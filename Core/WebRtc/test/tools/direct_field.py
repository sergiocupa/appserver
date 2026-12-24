#!/usr/bin/env python3
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Roda as ferramentas da sessao direta (6.7) de verdade, como num teste de campo: sobe o
#  direct_server, roda o direct_client em cada cenario e confere a linha RESULTADO dele.
#  Cenarios: loopback (cifrado, autenticado, verificado, aberto) e pelo proxy do cliente (perda,
#  atraso e variacao). Saida 0 se todos conferem.
#
#  --radio (6.8): cada perfil de rede de radio (radio_profiles.h) com FEC automatico e sem FEC, lado
#  a lado. Confere sempre: nenhum quadro corrompido, nenhum objeto fora do quadro, a sessao ativa
#  no fim (a banda minima nao a derruba). Mede: quadros entregues, perda e maior buraco do audio,
#  defasagem bipe x video, atraso p50/p95 de ponta a ponta, retomada depois de cada queda (s ate o
#  video voltar a 15 quadros/s), e no perfil banda o tempo da taxa descer ao gargalo e voltar.
#
#  uso: python direct_field.py [--bin <pasta dos executaveis>] [--duration s] [--only nome,...] [--emulator 'qemu-aarch64-static -L /usr/aarch64-linux-gnu']
#       python direct_field.py --radio [--only perfil,...] [--fec auto,nunca]
#  (padrao: x64\Release\tools no Windows, ~/.cache/webrtc-build/x64 no Linux)

import argparse, csv, json, os, re, subprocess, sys, tempfile, time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..'))
VIDEO = os.path.join(ROOT, 'WebRtc', 'test', 'data', 'media', 'marked_h264_640.264')

# nome, argumentos do servidor, argumentos do cliente, fracao minima dos quadros (a perda que a rede
# ruim leva: quadro sem recuperacao a tempo e descartado, e os seguintes esperam o proximo IDR)
SCENARIOS = [
    ('ciphered',          ['--modes', 'ciphered'],     [], 0.97),
    ('authenticated',      ['--modes', 'authenticated'], [], 0.97),
    ('verified',       ['--no-tls'],              ['--no-tls'], 0.97),
    ('open',           ['--no-tls', '--modes', 'open'], ['--no-tls'], 0.97),
    ('proxy 3% 30 ms',   ['--modes', 'ciphered'],     ['--loss', '30', '--delay', '30'], 0.90),
    ('proxy 8% 80 ms',   ['--no-tls'],              ['--no-tls', '--loss', '80', '--delay', '80', '--delay-variation', '10'], 0.60),
]


EMULATOR = []


def exe(folder, name):
    for n in (name + '.exe', name):
        c = os.path.join(folder, n)
        if os.path.exists(c):
            return EMULATOR + [c]
    sys.exit('did not find %s in %s' % (name, folder))


def server(folder, port, args):
    p = subprocess.Popen(exe(folder, 'direct_server') + ['--port', str(port), '--ip', '127.0.0.1', '--video', VIDEO, '--quiet'] + args,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    fingerprint = None
    end = time.time() + 10
    while time.time() < end:
        line = p.stdout.readline()
        if not line:
            break
        m = re.match(r'fingerprint: (\S+)', line)
        if m:
            fingerprint = m.group(1)
        if line.startswith('listening') and '--no-tls' in args:
            break
        if fingerprint:
            break
    return p, fingerprint


def run_(folder, name, sargs, cargs, duration, port):
    p, fingerprint = server(folder, port, sargs)
    cmd = exe(folder, 'direct_client') + ['--server', '127.0.0.1:%d' % port, '--json', '--quiet'] + (['--duration', str(duration)] if duration else []) + cargs
    if fingerprint and '--no-tls' not in cargs:
        cmd += ['--fingerprint', fingerprint]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=(duration or 200) + 30)
        output = r.stdout
    finally:
        p.terminate()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
    m = re.search(r'^RESULT (\{.*\})$', output, re.M)
    if not m:
        return None, output
    return json.loads(m.group(1)), output


# Passos de cada perfil (ms), na ordem de radio_profiles.c: para achar as quedas e a mudanca de banda.
PROFILES = {
    'drops':        [(10000, 'ok'), (1000, 'drop'), (10000, 'ok'), (5000, 'drop'), (10000, 'ok'), (15000, 'drop'), (10000, 'ok'), (40000, 'drop'), (15000, 'ok')],
    'short_drops': [(5000, 'ok'), (1000, 'drop'), (8000, 'ok'), (4000, 'drop'), (8000, 'ok')],
    'bursts':       [(30000, 'ok')],
    'bandwidth':         [(10000, 'ok'), (15000, 'narrow'), (15000, 'ok')],
    'rtt':           [(10000, 'ok'), (10000, 'ok'), (10000, 'ok'), (10000, 'ok')],
    'radio':         [(10000, 'ok'), (10000, 'narrow'), (1000, 'drop'), (14000, 'ok')],
    'minimum':        [(30000, 'narrow')],
}


def read_series(arq):
    with open(arq, newline='') as f:
        return [{k: float(v) for k, v in l.items()} for l in csv.DictReader(f)]


def resumptions(series, steps_list):
    """Para cada queda: segundos entre o fim dela (pelo passo do proxy) e o primeiro segundo com 15 quadros ou mais."""
    v = []
    drop_end = None
    for i, l in enumerate(series):
        p = int(l['step'])
        if 0 <= p < len(steps_list) and steps_list[p][1] == 'drop':
            drop_end = i
        elif drop_end is not None and p >= 0:
            j = next((k for k in range(drop_end + 1, len(series)) if series[k]['video_q'] >= 15), None)
            v.append(j - drop_end if j is not None else None)
            drop_end = None
    return v


def adaptacao(series, steps_list):
    """Perfil com banda estreita: s ate o video caber no gargalo (<= 300 kbit/s) e, depois, ate voltar a 80% do antes."""
    est = [i for i, l in enumerate(series) if 0 <= int(l['step']) < len(steps_list) and steps_list[int(l['step'])][1] == 'narrow']
    if not est or est[0] < 3:
        return None, None
    before = sorted(l['video_kbps'] for l in series[est[0] - 4:est[0]])[1]
    go_down = next((k - est[0] for k in est if series[k]['video_kbps'] <= 300), None)
    after = [i for i in range(est[-1] + 1, len(series))]
    wrap_ = next((k - est[-1] for k in after if series[k]['video_kbps'] >= 0.8 * before), None)
    return go_down, wrap_


def radio(o):
    only = [x for x in o.only.split(',') if x]
    fecs = [x for x in o.fec.split(',') if x]
    failures = 0
    port = 5640 + (os.getpid() % 200)
    print('%-14s %-5s %6s %6s %5s %5s %7s %7s %7s %6s %6s %6s %-14s %-9s %s' % ('profile', 'fec', 'video', 'entr.%', 'corr.', 'obj!', 'aud.%', 'gap', 'defas.', 'p50', 'p95',
                                                                          'recFEC', 'resume s', 'rate s', 'result'))
    for name, steps_list in PROFILES.items():
        if only and name not in only:
            continue
        for fec in fecs:
            port += 1
            series_file = os.path.join(tempfile.gettempdir(), 'direto_radio_%s_%s.csv' % (name, fec))
            r, output = run_(o.bin, name, ['--no-tls', '--fec', fec, '--max-rate', '4000'], ['--no-tls', '--profile', name, '--series', series_file], 0, port)
            if not r:
                failures += 1
                print('%-14s %-5s without RESULT; client output:\n%s' % (name, fec, output[-1500:]))
                continue
            series = read_series(series_file)
            ret = resumptions(series, steps_list)
            go_down, wrap_ = adaptacao(series, steps_list) if name in ('bandwidth', 'radio') else (None, None)
            delivered = 100.0 * r['video'] / max(1, r['video'] + r['lost'])
            audio = 100.0 * r['audio'] / max(1, r['audio'] + r['audio_lost'])
            errors_list = []
            if r['corrupted']:
                errors_list.append('corrupted frame')
            if r['wrong_object']:
                errors_list.append('object outside the frame')
            if r['final_state'] not in (2, 3):
                errors_list.append('the session dropped (state %d)' % r['final_state'])
            if r['message_outside']:
                errors_list.append('message out of order')
            if any(x is None or x > 6 for x in ret):
                errors_list.append('did not resume within 6 s after a drop: %s' % ret)
            failures += 1 if errors_list else 0
            print('%-14s %-5s %6d %6.1f %5d %5d %7.1f %7d %7.2f %6.0f %6.0f %6d %-14s %-9s %s' % (
                name, fec, r['video'], delivered, r['corrupted'], r['wrong_object'], audio, r['audio_max_gap_ms'], r['skew_max_ms'],
                r['delay_p50_ms'], r['delay_p95_ms'], r['fec_recovered'], ','.join('-' if x is None else str(x) for x in ret) or '-',
                '-' if go_down is None and wrap_ is None else '%s/%s' % (go_down, wrap_), 'ok' if not errors_list else 'FALHOU: ' + '; '.join(errors_list)), flush=True)
    print('output', 1 if failures else 0)
    return 1 if failures else 0


def main():
    a = argparse.ArgumentParser()
    default_value = os.path.join(ROOT, 'x64', 'Release', 'tools') if os.name == 'nt' else os.path.expanduser('~/.cache/webrtc-build/x64')
    a.add_argument('--bin', default=default_value)
    a.add_argument('--duration', type=float, default=8)
    a.add_argument('--only', default='')
    a.add_argument('--emulator', default='')
    a.add_argument('--radio', action='store_true')
    a.add_argument('--fec', default='auto,never')
    o = a.parse_args()
    EMULATOR.extend(o.emulator.split())
    if o.radio:
        return radio(o)
    only = [x for x in o.only.split(',') if x]
    failures = 0
    port = 5440 + (os.getpid() % 200)
    print('%-16s %6s %6s %6s %6s %7s %6s %8s %6s %5s %s' % ('scenario', 'video', 'perd.', 'corr.', 'objs', 'casad.', 'beeps', 'defas.ms', 'msgs', 'fec', 'result'))
    for name, sargs, cargs, fraction in SCENARIOS:
        if only and name.split()[0] not in only and name not in only:
            continue
        port += 1
        r, output = run_(o.bin, name, sargs, cargs, o.duration, port)
        if not r:
            failures += 1
            print('%-16s without RESULT; client output:\n%s' % (name, output[-2000:]))
            continue
        # perda: recebidos sobre a faixa de numeros que chegou (o comeco atrasado, como no qemu, nao conta)
        received = r['video'] / max(1, r['video'] + r['lost'])
        ok = r['ok'] == 1 and received >= fraction and r['video'] >= int(o.duration * 30 * 0.5) and r['matched'] >= r['objects'] - r['no_frame'] and r['messageList'] >= int(o.duration) - 2
        failures += 0 if ok else 1
        print('%-16s %6d %6d %6d %6d %7d %6d %8.3f %6d %5d %s%s' % (name, r['video'], r['lost'], r['corrupted'], r['objects'], r['matched'], r['beeps'],
                                                              r['skew_max_ms'], r['messageList'], r['fec_recovered'], 'ok' if ok else 'FAILED',
                                                              '' if ok else ' (%s)' % r['reason']))
    print('output', 1 if failures else 0)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
