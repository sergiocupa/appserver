//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Testes do WebRtc: execucao de um caso com verificacao de vazamento.
//
//  Todo caso roda por wrtc_test_run(), tanto no Gerenciador de Testes do Visual Studio
//  (registry.cpp) quanto no executor de linha de comando (executor.c, Linux/ARM/CTest).
//  Ela compara os blocos vivos do pool do xplatbase antes e depois do caso: sobrou bloco,
//  o caso falha com a contagem, mesmo que todas as asserções tenham passado.
//
//  Tambem compara os contadores de objetos vivos por tipo (wrtc_counter_*, em base/): a
//  falha diz QUAL tipo sobrou ("sobrou 1 WrtcIceAgent"). E por eles que um objeto da
//  BoringSSL esquecido aparece, porque a BoringSSL aloca com o malloc dela, fora do pool.
//  Nao e o mem_leak_watch do xplatbase: aquele e para o servidor rodando (so Windows, so
//  blocos de ate 16 KB); este e exato, nas tres plataformas, para qualquer tamanho.

#ifndef WRTC_RUN_CASE_H
#define WRTC_RUN_CASE_H

#include "ctest_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*WrtcCaseFn)(TestResult*);

/* Inicializa o xplatbase uma vez por processo (o Release do Windows nao chama sozinho). */
void wrtc_test_init(void);

/* Roda o caso e acusa vazamento de blocos do pool. */
void wrtc_test_run(WrtcCaseFn fn, TestResult* r);

/* Blocos vivos no pool agora (alocados - liberados, todas as threads). */
long long wrtc_test_live_blocks(void);

#ifdef __cplusplus
}
#endif

#endif
