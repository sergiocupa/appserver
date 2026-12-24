#!/bin/bash
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  coturn no WSL para o relay com o Chrome do Windows (pendencia 4.12, A11/A19). O coturn.sh escuta
#  so em 127.0.0.1 do Linux; aqui ele escuta no IP do WSL, que o Windows alcanca, e retransmite pelo
#  mesmo IP. So enquanto o teste roda; o servico de sistema continua desligado.
#
#  uso (no WSL):  bash coturn_chrome.sh start   -> imprime  ip:porta usuario senha
#                 bash coturn_chrome.sh para
#  no Windows:    python interop/restart49.py --only relay --external-turn "<o que o start imprimiu>"

DIR=${WEBRTC_BUILD:-$HOME/.cache/webrtc-build}
PORT=34781
PID="$DIR/coturn_chrome.pid"
mkdir -p "$DIR"

stop_coturn() {
    [ -f "$PID" ] && kill "$(cat "$PID")" 2> /dev/null
    rm -f "$PID"
}

case "$1" in
start)
    command -v turnserver > /dev/null || { echo "coturn not installed" >&2; exit 77; }
    stop_coturn
    IP=$(hostname -I | awk '{print $1}')
    [ -n "$IP" ] || { echo "no IP in WSL" >&2; exit 1; }
    # setsid/nohup: o coturn sobrevive ao fim desta sessao do wsl (o Windows chama inicia e depois roda o teste)
    setsid nohup turnserver -n --listening-ip="$IP" --listening-port=$PORT --relay-ip="$IP" \
        --min-port=49500 --max-port=49599 --lt-cred-mech --user=ana:segredo --realm=exemplo.org \
        --fingerprint --no-tcp --no-tls --no-dtls --no-tcp-relay --no-cli \
        --no-stdout-log --simple-log --log-file="$DIR/coturn_chrome.log" --pidfile="$PID" > /dev/null 2>&1 &
    for _ in $(seq 1 25); do
        ss -uln 2> /dev/null | grep -q "$IP:$PORT" && break
        sleep 0.2
    done
    ss -uln 2> /dev/null | grep -q "$IP:$PORT" || { echo "coturn did not start (see $DIR/coturn_chrome.log)" >&2; para; exit 1; }
    echo "$IP:$PORT ana segredo"
    ;;
stop) stop_coturn ;;
*) echo "usage: $0 start|stop" >&2; exit 2 ;;
esac
