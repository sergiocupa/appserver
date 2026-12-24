//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): FEC de paridade do RFC 8627 (FlexFEC), variante de L colunas e D
//  linhas fixas (R = 0, F = 1), para a sessao direta (fase 6).
//
//  Um fluxo de reparo (SSRC e payload type proprios; o SSRC protegido vai no CSRC, CC = 1)
//  protege um fluxo de midia. Os pacotes de midia sao numerados em blocos de L x D pelo SEQ:
//    - linhas: cada L pacotes seguidos geram um reparo (campo D = 0 se nao houver colunas, D = 1
//      se houver);
//    - colunas (D >= 2): no fim do bloco, cada coluna (SN, SN+L, ..., SN+(D-1)L) gera um reparo
//      (campo D = D).
//  O reparo leva o XOR da "cadeia" de cada pacote (RFC 8627 6.2): os 2 primeiros bytes do
//  cabecalho RTP, o tamanho menos 12, o timestamp e tudo depois dos 12 bytes do cabecalho,
//  completando com zeros ate o maior. A recepcao recupera um pacote que falta sozinho na sua
//  linha ou coluna, e repete enquanto um recuperado destrava outro (decodificacao iterativa do
//  2-D, RFC 8627 6.3.4).
//
//  O FEC trabalha sobre o RTP em claro: gera antes da protecao e recupera depois dela. Nada
//  aloca por pacote: os buffers sao do tamanho do bloco e da janela, alocados na criacao.

#ifndef WRTC_FEC_H
#define WRTC_FEC_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_FEC_MAX_L       32
#define WRTC_FEC_MAX_D       32
#define WRTC_FEC_PACKET_MAX  1600         /* maior pacote de midia protegido */
#define WRTC_FEC_OVERHEAD       24           /* reparo = maior protegido + 12 (CSRC e cabecalho FEC) + 12 */

typedef struct WrtcFecConfig
{
    uint32_t ssrc_protected;
    uint32_t ssrc_fec;
    uint8_t  pt_fec;
    uint8_t  L, D;                        /* L >= 1; D = 0 so linhas, D >= 2 linhas e colunas */
} WrtcFecConfig;

typedef struct WrtcFecCounters
{
    long long media, repairs, recovered, unrecovered, ignored, malformed;
} WrtcFecCounters;

/* ------------------------------------------------------------------ quem manda */

typedef struct WrtcFecGenerator WrtcFecGenerator;

WrtcFecGenerator* wrtc_fec_generator_create(const WrtcFecConfig* c);
void            wrtc_fec_generator_destroy(WrtcFecGenerator* g);
/* Um pacote RTP de midia (em claro, na ordem do SEQ). Pacote de outro SSRC e ignorado. */
int             wrtc_fec_generator_put(WrtcFecGenerator* g, const uint8_t* rtp, size_t n);
/* Proximo reparo pronto (pacote RTP inteiro, sem extensao): tamanho, 0 se nenhum, ou erro. */
int             wrtc_fec_generator_next(WrtcFecGenerator* g, uint8_t* buf, size_t cap);
/* Muda L e D a partir do proximo bloco (L = 0: desliga; os pacotes so passam). */
int             wrtc_fec_generator_levels(WrtcFecGenerator* g, uint8_t L, uint8_t D);
const WrtcFecCounters* wrtc_fec_generator_counters(const WrtcFecGenerator* g);

/* ------------------------------------------------------------------ quem recebe */

typedef struct WrtcFecReceiver WrtcFecReceiver;

/* 'janela': pacotes de midia guardados para recuperar (potencia de 2; 0 = 1024). */
WrtcFecReceiver* wrtc_fec_receiver_create(uint32_t ssrc_protected, uint32_t ssrc_fec, size_t window);
void             wrtc_fec_receiver_destroy(WrtcFecReceiver* r);
/* Um pacote de midia que chegou (em claro): guarda uma copia e tenta os reparos pendentes. */
int              wrtc_fec_receiver_media(WrtcFecReceiver* r, const uint8_t* rtp, size_t n);
/* Um reparo que chegou: guarda e tenta recuperar. Aceita extensao no cabecalho (pulada). */
int              wrtc_fec_receiver_repair(WrtcFecReceiver* r, const uint8_t* rtp, size_t n);
/* Proximo pacote de midia recuperado (RTP inteiro, como o original): tamanho, 0 se nenhum. */
int              wrtc_fec_receiver_recovered(WrtcFecReceiver* r, uint8_t* buf, size_t cap);
const WrtcFecCounters* wrtc_fec_receiver_counters(const WrtcFecReceiver* r);

#ifdef __cplusplus
}
#endif

#endif
