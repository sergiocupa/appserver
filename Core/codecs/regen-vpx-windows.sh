#!/bin/bash
#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  Regenera a configuracao da libvpx usada pelo libvpx.vcxproj (Windows x64): vpx_config.h/.asm/.c,
#  vpx_version.h e os *_rtcd.h, em Core/codecs/vpx/. Roda no WSL (ou em qualquer Linux com bash, perl e
#  make): o configure da libvpx so roda em shell POSIX, e o alvo x86_64-win64-vs17 gera os arquivos
#  para o MSVC sem precisar do compilador.
#
#  Por que existe: esses arquivos eram gerados a mao e o .gitignore da propria libvpx os ignora, entao
#  um clone novo nao compilava a libvpx no Windows (achado de 16/11). Agora o .gitignore de
#  Core/codecs/vpx deixa versionar os oito, e este script e o caminho para refaze-los.
#
#  Opcoes: VP9 (codifica e decodifica) e VP8 so decodifica (16/11). Quem mudar as opcoes aqui
#  confere a lista de fontes do libvpx.vcxproj contra o vpx.vcxproj que o make gera na pasta de
#  trabalho (ele fica la, para isso).
#
#  uso: bash Core/codecs/regen-vpx-windows.sh

set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$AQUI/vpx"
WORK=${VPX_WORK:-$HOME/.cache/vpx-config-vs17}
OPTIONS="--target=x86_64-win64-vs17 --disable-vp8-encoder --enable-vp8-decoder --enable-vp9 --enable-vp9-encoder
        --enable-vp9-decoder --enable-runtime-cpu-detect --disable-examples --disable-tools --disable-docs
        --disable-unit-tests --disable-install-docs --as=nasm"
GENERATED="vpx_config.h vpx_config.asm vpx_config.c vpx_version.h vp8_rtcd.h vp9_rtcd.h vpx_dsp_rtcd.h vpx_scale_rtcd.h"

rm -rf "$TRAB"; mkdir -p "$TRAB"
# copia o fonte sem o que o configure gera (ele recusa rodar fora da arvore se achar vpx_config.h)
( cd "$SRC" && tar --exclude=./vpx_config.h --exclude=./vpx_config.asm --exclude=./vpx_config.c --exclude=./vpx_version.h \
      --exclude='./*_rtcd.h' --exclude=./config.mk --exclude=./config.log --exclude=./Makefile \
      --exclude='./libs-*.mk' --exclude='./solution-*.mk' -cf - . ) | ( cd "$TRAB" && tar -xf - )
cd "$TRAB"
# shellcheck disable=SC2086
./configure $OPCOES > configure.log 2>&1 || { tail -20 configure.log; exit 1; }
make > make.log 2>&1 || { tail -20 make.log; exit 1; }      # gera os *_rtcd.h e o vpx.vcxproj de referencia
for f in $GERADOS; do cp "$f" "$SRC/$f"; done
echo "regenerated in $SRC: $GERADOS"
echo "source reference: $TRAB/vpx.vcxproj"
grep -E "CONFIG_VP8_(EN|DE)CODER|CONFIG_VP9_(EN|DE)CODER" "$SRC/vpx_config.h"
