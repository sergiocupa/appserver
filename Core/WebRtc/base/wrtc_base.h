//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): tipos, codigos de retorno e alocacao comuns a todas as camadas.
//
//  Camadas do projeto (pasta = camada; uma camada so inclui camadas de nivel MENOR):
//    0 base         1 cripto
//    2 stun, sdp, rtp, sctp
//    3 turn, dtls, srtp, midia, datachannel
//    4 ice          5 conexao
//  Os includes sempre trazem a camada no caminho ("base/wrtc_base.h"), e o teste
//  Architecture.WebRtcLayers confere a regra. So crypto/ inclui a BoringSSL.

#ifndef WRTC_BASE_H
#define WRTC_BASE_H

#include <stddef.h>
#include <stdint.h>
#include "xplatbase.h"
#include "memory_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Codigos de retorno: 0 = sucesso, negativo = erro. Funcoes que devolvem tamanho ou
 * contagem usam o valor >= 0 para o resultado e os mesmos negativos para erro. */
typedef enum WrtcError
{
    WRTC_OK              =  0,
    WRTC_ERROR            = -1,   /* falha generica */
    WRTC_ERROR_ARGUMENT  = -2,   /* ponteiro nulo, tamanho invalido */
    WRTC_ERROR_SHORT      = -3,   /* dado acaba antes do esperado (leitura) ou nao cabe (escrita) */
    WRTC_ERROR_FORMAT    = -4,   /* mensagem malformada */
    WRTC_ERROR_MEMORY    = -5,
    WRTC_ERROR_CRYPTO     = -6,   /* falha na biblioteca de criptografia ou autenticacao invalida */
    WRTC_ERROR_STATE     = -7,   /* chamada fora de ordem */
    WRTC_ERROR_SUPPORT    = -8,   /* recurso nao suportado */
    WRTC_ERROR_REPEATED   = -9,   /* pacote repetido ou antigo demais (janela anti-repeticao) */
    WRTC_ERROR_CLOSED    = -10   /* o outro lado fechou (fim de fluxo TCP) */
} WrtcError;

/* Alocacao: pelo pool do xplatbase, para os testes contarem blocos vivos. So na verificacao com
 * AddressSanitizer (WRTC_SANITIZAR no CMake) vai direto ao malloc do sistema: o pool corta os
 * blocos de faixas de 64 KB, e um estouro dentro da faixa passaria sem ser visto. */
#ifdef WRTC_SANITIZAR
#include <stdlib.h>
static inline void* wrtc_system_alloc(size_t n, int zero) { return zero ? calloc(1, n ? n : 1u) : malloc(n ? n : 1u); }
static inline void* wrtc_system_realloc(void* p, size_t n) { return realloc(p, n ? n : 1u); }
#define wrtc_alloc(n)      wrtc_system_alloc((size_t)(n), 0)
#define wrtc_alloc_zero(n) wrtc_system_alloc((size_t)(n), 1)
#define wrtc_realloc(p, n) wrtc_system_realloc((p), (size_t)(n))
#define wrtc_free(p)     free(p)
#else
#define wrtc_alloc(n)      memop_alloc_raw((uint64)(n))
#define wrtc_alloc_zero(n) memop_calloc_raw(1, (uint64)(n))
#define wrtc_realloc(p, n) memop_realloc_raw((p), (uint64)(n))
#define wrtc_free(p)     memop_free_raw(p)
#endif

/* Objetos vivos por tipo, para achar vazamento pelo NOME do tipo.
 *
 * Cada modulo declara um contador estatico por tipo de objeto de vida longa e chama
 * wrtc_counter_add ao criar e wrtc_counter_remove ao destruir. O contador entra sozinho
 * na lista global no primeiro uso: esta camada nao conhece os tipos das camadas de cima.
 * Os testes conferem que cada contador volta ao valor de antes do caso e dizem qual tipo
 * sobrou -- inclusive os objetos da BoringSSL, que ficam fora do pool. Em producao, a lista
 * diz quantos de cada tipo existem agora.
 *
 * So objetos de vida longa, nada por pacote: um contador global disputado por varias threads
 * a cada pacote custaria em escala. Operacoes atomicas do xplatbase. */
typedef struct WrtcCounter
{
    const char*          name;
    int64_t              alive;        /* so pelas funcoes abaixo (atomico) */
    int32_t              registered;   /* idem */
    struct WrtcCounter* next;         /* lista global, o mais recente primeiro */
} WrtcCounter;

#define WRTC_COUNTER(name) { (name), 0, 0, NULL }

void                wrtc_counter_add(WrtcCounter* c);
void                wrtc_counter_remove(WrtcCounter* c);
long long           wrtc_counter_live(const WrtcCounter* c);
const WrtcCounter* wrtc_counters(void);                  /* o primeiro; os demais por ->prox */
const WrtcCounter* wrtc_counter_find(const char* name);   /* NULL se nenhum desse tipo nasceu ainda */

/* Versao desta biblioteca. */
const char* wrtc_version(void);

/* Identificador da thread atual (para conferir em que thread um callback roda). */
uint64_t wrtc_thread_id(void);

/* Texto curto de um WrtcError (para log e mensagens de teste). */
const char* wrtc_error_text(int error);

#ifdef __cplusplus
}
#endif

#endif
