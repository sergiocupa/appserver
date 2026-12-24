//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): instante de captura pelo SR (RFC 3550 6.4.1), base da sincronia
//  labial.
//
//  Cada SR liga um instante NTP do remetente a um timestamp RTP. Com os ultimos SR (ate
//  WRTC_SYNC_MAX), uma reta pelos minimos quadrados da o instante NTP de qualquer timestamp,
//  inclusive com o relogio RTP do remetente andando um pouco diferente do NTP dele (deriva). Com
//  um SR so, ou com SRs que cobrem menos de 500 ms, vale o relogio nominal. Timestamp e NTP sao desenrolados (voltas de 32 bits).
//  Duas fontes do mesmo remetente (audio e video) caem no mesmo eixo NTP: a diferenca entre os
//  instantes e a defasagem a corrigir.
//
//  SR que volta no tempo, ou que fica longe da reta (> 50 ms), indica reinicio da fonte: o
//  historico recomeca dele.

#ifndef WRTC_SYNC_H
#define WRTC_SYNC_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_SYNC_MAX 16

typedef struct WrtcSync
{
    uint32_t clock_rate;
    int      n, next;
    int64_t  ntp_us[WRTC_SYNC_MAX];   /* instante do SR, em us desde 1900 */
    int64_t  rtp[WRTC_SYNC_MAX];      /* timestamp desenrolado */
    uint32_t last_ts;
    int64_t  last_rtp;
    /* reta: ntp_us = ref_ntp + inclinacao * (rtp - ref_rtp) */
    int64_t  ref_ntp, ref_rtp;
    double   slope;              /* us por tick */
    long long restarts;
} WrtcSync;

void wrtc_sync_init(WrtcSync* s, uint32_t clock_rate);
/* Um SR: 1 se entrou na reta, 0 se recomecou o historico por ele. */
int  wrtc_sync_sr(WrtcSync* s, uint64_t ntp, uint32_t rtp_ts);
/* Instante NTP (us desde 1900) do timestamp; 0 se ainda nao houve SR. */
int  wrtc_sync_instant(const WrtcSync* s, uint32_t ts, int64_t* ntp_us);

/* NTP de 64 bits <-> us desde 1900. */
int64_t  wrtc_ntp_to_us(uint64_t ntp);
uint64_t wrtc_us_to_ntp(int64_t us);

#ifdef __cplusplus
}
#endif

#endif
