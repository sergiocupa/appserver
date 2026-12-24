#!/bin/bash
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Compila o WebRtc sozinho e roda os testes no Linux x64 e no Linux ARM64 (emulado pelo qemu).
#  O build fica fora de /mnt (no WSL o disco do Windows e lento): $WEBRTC_BUILD ou
#  ~/.cache/webrtc-build. Usa $JOBS nucleos (padrao 4). Se o coturn estiver instalado, sobe uma
#  instancia em loopback durante os testes (test/tools/coturn.sh).
#  'asan' (fora de 'todas', 2 a 3 vezes mais lento): x64 com AddressSanitizer, UBSan e deteccao de
#  vazamento (WRTC_SANITIZE: alocacao pelo malloc do sistema; os 2 casos do pool saem pulados).
#
#  'tsan' (fora de 'todas', 5 a 15 vezes mais lento): x64 com ThreadSanitizer, supressoes em
#  test/tsan.supp (vazio desde 27/10); qualquer corrida reprova o caso.
#
#  uso: bash run_linux.sh [x64|arm64|all|asan|tsan]   (padrao: all)

set -euo pipefail
WR=$(cd "$(dirname "$0")/.." && pwd)
B=${WEBRTC_BUILD:-$HOME/.cache/webrtc-build}
JOBS=${JOBS:-4}
TARGET=${1:-all}
RC=0

run_build() {   # $1 = name, demais = argumentos do cmake
    local name=$1; shift
    echo "== $name ($(date +%T))"
    cmake -S "$WR" -B "$B/$name" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@" > "$B/$name.cmake.log" 2>&1 \
        || { echo "cmake failed: $B/$name.cmake.log"; tail -20 "$B/$name.cmake.log"; return 1; }
    nice -n 10 cmake --build "$B/$name" -j "$JOBS" > "$B/$name.build.log" 2>&1 \
        || { echo "build failed: $B/$name.build.log"; grep -E "error|erro" "$B/$name.build.log" | head -20; return 1; }
    grep -E "warning:" "$B/$name.build.log" | grep -v "/xplatbase/" | sort -u | head -20 || true
    # uma rodada so: a saida vem dela (10/11: uma segunda rodada silenciosa decidia o resultado e
    # escondia falha intermitente da primeira); o log inteiro fica em $B/<nome>.ctest.log
    local rc=0
    ${CTEST_PREFIX:-} ctest --test-dir "$B/$name" --output-on-failure > "$B/$name.ctest.log" 2>&1 || rc=$?
    grep -E "Test +#|tests passed|tests failed|Failed|Skipped|\*\*\*" "$B/$name.ctest.log" | grep -v "Passed" || true
    return $rc
}

mkdir -p "$B"
# antes de qualquer coisa: verificacao do ambiente e dados gerados por demanda (etapa 7.2; no WSL
# sem FFmpeg o prepare_data.py passa o trabalho ao Python e ao FFmpeg do Windows)
python3 "$WR/test/tools/prepare_data.py" || { echo "== environment check failed: nothing runs"; exit 1; }
# coturn em loopback para os casos de interoperabilidade TURN/ICE (pulados sem ele)
source "$WR/test/tools/coturn.sh"
coturn_start "$B" || true
trap coturn_stop EXIT
if [ "$TARGET" = x64 ] || [ "$TARGET" = all ]; then run_build x64 || RC=1; fi
if [ "$TARGET" = arm64 ] || [ "$TARGET" = all ]; then
    run_build arm64 -DCMAKE_TOOLCHAIN_FILE="$WR/cmake/aarch64-linux-gnu.cmake" || RC=1
    file "$B/arm64/webrtc_test" | sed 's/, BuildID.*//'
fi
if [ "$TARGET" = asan ]; then
    export ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1
    run_build asan -DWRTC_SANITIZE=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo || RC=1
fi
if [ "$TARGET" = tsan ]; then
    export TSAN_OPTIONS="suppressions=$WR/test/tsan.supp second_deadlock_stack=1"
    # kernel com vm.mmap_rnd_bits 32 (WSL 6.x): o TSan do gcc 13 aborta com "unexpected memory
    # mapping". Sem mexer no sistema: a aleatoriedade de endereco desligada so nestes processos
    CTEST_PREFIX="setarch $(uname -m) -R"
    run_build tsan -DWRTC_TSAN=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo || RC=1
fi
echo "== end ($(date +%T)), exit $RC"
exit $RC
