#!/bin/bash
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Refaz a BoringSSL embutida para Linux x64 e Linux ARM64 (compilacao cruzada), copia os
#  cabecalhos e as bibliotecas para esta pasta e roda a fumaca nas duas (ARM pelo qemu).
#
#  Precisa: gcc/g++, cmake >= 3.22, ninja, aarch64-linux-gnu-gcc/g++, qemu-aarch64-static.
#  O build roda fora de /mnt (no WSL, o disco do Windows e lento): $WEBRTC_BSSL_BUILD ou
#  ~/.cache/webrtc-boringssl. Uso de CPU limitado a $JOBS nucleos (padrao 4), prioridade baixa.
#
#  uso: bash build_linux.sh

set -euo pipefail
AQUI=$(cd "$(dirname "$0")" && pwd)
COMMIT=d3bf4795ad5b79d646cddf2fec687da5b9b502db
SHA256=692c43fec31bb3a638859bf447a25bdd62ab240ff7b2fdb4210af10e32c6119f
ARQ=$AQUI/_source/boringssl-${COMMIT:0:12}.tar.gz
B=${WEBRTC_BSSL_BUILD:-$HOME/.cache/webrtc-boringssl}
JOBS=${JOBS:-4}

echo "== fonte"
mkdir -p "$AQUI/_source"
if [ ! -f "$ARQ" ]; then
    curl -sSL -o "$ARQ" "https://codeload.github.com/google/boringssl/tar.gz/$COMMIT"
fi
OBT=$(sha256sum "$ARQ" | awk '{print $1}')
if [ "$OBT" != "$SHA256" ]; then echo "SHA-256 nao confere: $OBT (esperado $SHA256)"; exit 1; fi
echo "   $ARQ (SHA-256 confere)"
rm -rf "$B/src"; mkdir -p "$B/src"
tar xzf "$ARQ" -C "$B/src" --strip-components=1

cat > "$B/aarch64.cmake" <<'FIM'
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
set(CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
FIM

compila() {   # $1 = nome da plataforma, $2 = strip, demais = argumentos do cmake
    local nome=$1 strip=$2; shift 2
    echo "== $nome ($(date +%T))"
    cmake -GNinja -S "$B/src" -B "$B/$nome" -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON "$@" > "$B/$nome.cmake.log" 2>&1
    nice -n 10 ninja -C "$B/$nome" -j"$JOBS" crypto ssl > "$B/$nome.ninja.log" 2>&1
    mkdir -p "$AQUI/lib/$nome"
    for f in libcrypto.a libssl.a; do
        local src; src=$(find "$B/$nome" -maxdepth 2 -name "$f" | head -1)
        "$strip" --strip-debug -o "$AQUI/lib/$nome/$f" "$src"
    done
    ls -la "$AQUI/lib/$nome"
}

compila linux-x64   strip
compila linux-arm64 aarch64-linux-gnu-strip -DCMAKE_TOOLCHAIN_FILE="$B/aarch64.cmake"

echo "== cabecalhos e licenca"
rm -rf "$AQUI/include"; mkdir -p "$AQUI/include"
cp -r "$B/src/include/openssl" "$AQUI/include/"
cp "$B/src/LICENSE" "$AQUI/LICENSE"
echo "   $(ls "$AQUI/include/openssl" | wc -l) cabecalhos"

echo "== fumaca"
I="-I$AQUI/include"
gcc -O2 -std=c11 $I "$AQUI/teste/fumaca.c" "$AQUI/lib/linux-x64/libssl.a" "$AQUI/lib/linux-x64/libcrypto.a" -lpthread -lstdc++ -o "$B/fumaca-x64"
aarch64-linux-gnu-gcc -O2 -std=c11 $I "$AQUI/teste/fumaca.c" "$AQUI/lib/linux-arm64/libssl.a" "$AQUI/lib/linux-arm64/libcrypto.a" -lpthread -lstdc++ -o "$B/fumaca-arm64"
"$B/fumaca-x64"
qemu-aarch64-static -L /usr/aarch64-linux-gnu "$B/fumaca-arm64"
file "$B/fumaca-arm64" | sed 's/,.*//'
echo "== fim ($(date +%T))"
