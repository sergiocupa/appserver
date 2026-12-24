//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): estatistica de recepcao de uma fonte RTP (RFC 3550, apendice A).
//
//    A.1  numero de sequencia estendido, com volta, pacote fora de ordem e reinicio da fonte
//         (salto maior que MAX_DROPOUT so vale quando o seguinte confirma). A validacao por
//         MIN_SEQUENTIAL fica de fora: no WebRTC o SRTP ja autentica a fonte.
//    A.3  perda acumulada (24 bits com sinal) e fracao perdida no intervalo entre relatorios.
//    A.8  jitter entre chegadas, na versao inteira do RFC (jitter * 16). Pacote recuperado por
//         retransmissao conta na sequencia mas nao no jitter (chegou atrasado de proposito).
//
//  Tambem guarda o ultimo SR do remetente, para o LSR e o DLSR do bloco de relatorio.

#ifndef WRTC_STATISTIC_H
#define WRTC_STATISTIC_H

#include "base/wrtc_base.h"
#include "rtp/wrtc_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcStatistic
{
    uint32_t ssrc, clock_rate;
    int      has;                     /* ja chegou o primeiro pacote */
    uint16_t max_seq;
    uint32_t cycles;                  /* voltas da sequencia, ja deslocadas (<< 16) */
    uint32_t base_seq, bad_seq;
    uint32_t received_count, expected_before, received_before;
    int      has_transit;
    uint32_t transit;
    uint32_t jitter16;                /* jitter * 16 */
    int      has_sr;
    uint32_t lsr;                     /* 32 bits do meio do NTP do ultimo SR */
    uint64_t arrival_sr_us;
} WrtcStatistic;

void     wrtc_stats_init(WrtcStatistic* s, uint32_t ssrc, uint32_t clock_rate);
/* Um pacote: 1 se contou, 0 se ficou de fora (salto grande esperando confirmacao). */
int      wrtc_stats_packet(WrtcStatistic* s, uint16_t seq, uint32_t ts, uint64_t arrival_us, int retransmission);
void     wrtc_stats_sr(WrtcStatistic* s, uint64_t ntp, uint64_t arrival_us);
/* Bloco de relatorio (fecha o intervalo da fracao perdida). */
void     wrtc_stats_block(WrtcStatistic* s, uint64_t now_us, WrtcRtcpBlock* b);
uint32_t wrtc_stats_jitter(const WrtcStatistic* s);      /* em unidades de timestamp */
uint32_t wrtc_stats_largest(const WrtcStatistic* s);       /* ciclos + maior SEQ (o campo do bloco) */
int32_t  wrtc_stats_lost(const WrtcStatistic* s);    /* acumulado, sem limitar a 24 bits */

/* Instante (relogio injetado, us) em unidades do relogio RTP, truncado a 32 bits. */
uint32_t wrtc_us_to_ticks(uint64_t us, uint32_t clock_rate);

#ifdef __cplusplus
}
#endif

#endif
