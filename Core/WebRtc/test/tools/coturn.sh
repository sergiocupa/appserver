#!/bin/bash
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  coturn (servidor TURN de referencia) para os testes de interoperabilidade, so em loopback e
#  so enquanto os testes rodam. Usado pelo run_linux.sh:
#      source coturn.sh; coturn_start <pasta-de-log>; ...ctest...; coturn_stop
#  Exporta WRTC_TURN_EXTERNAL="127.0.0.1:34780 ana segredo", que os casos Turn.CoturnInterop e
#  Ice.CoturnRelay leem; sem a variavel eles saem como PULADOS.
#
#  O servico de sistema que o pacote instala fica desligado (systemctl disable coturn): a porta
#  3478 nao fica ocupada e nada roda fora dos testes.

COTURN_PORT=34780

coturn_start() {
    local dir=${1:-/tmp}
    command -v turnserver > /dev/null || { echo "  coturn not installed: interoperability cases will be skipped"; return 1; }
    coturn_stop
    turnserver -n --listening-ip=127.0.0.1 --listening-port=$COTURN_PORT --relay-ip=127.0.0.1 \
        --min-port=49400 --max-port=49499 --lt-cred-mech --user=ana:segredo --realm=exemplo.org \
        --fingerprint --no-tcp --no-tls --no-dtls --no-tcp-relay --no-cli --allow-loopback-peers \
        --no-stdout-log --simple-log --log-file="$dir/coturn.log" --pidfile="$dir/coturn.pid" > /dev/null 2>&1 &
    COTURN_PID=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        ss -uln 2>/dev/null | grep -q "127.0.0.1:$COTURN_PORT" && break
        sleep 0.2
    done
    if ! ss -uln 2>/dev/null | grep -q "127.0.0.1:$COTURN_PORT"; then
        echo "  coturn did not start (see $dir/coturn.log)"; coturn_stop; return 1
    fi
    export WRTC_TURN_EXTERNAL="127.0.0.1:$COTURN_PORT ana segredo"
    echo "  coturn $(turnserver --version 2>/dev/null | head -1) at 127.0.0.1:$COTURN_PORT (pid $COTURN_PID)"
}

coturn_stop() {
    if [ -n "${COTURN_PID:-}" ]; then kill "$COTURN_PID" 2> /dev/null || true; wait "$COTURN_PID" 2> /dev/null || true; fi
    COTURN_PID=
    unset WRTC_TURN_EXTERNAL
}
